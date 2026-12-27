// The client of a Kvasir debug probe (uc_log/probe/Client.hpp) and the transport the printer's reader uses on it
// (uc_log/probe/ProbeTransport.hpp), against the fake probe (support/FakeProbe.hpp): the preamble and the hello, every
// request, refusals, answers taken in the order asked, what kills a client, the stream channel; the transport's
// memory, core and reset calls as requests; what the probe does by itself - a wait, a profile, alone and beside the
// log; flashing - the sectors as the probe gets them, what is refused, a failure in the middle, the target exclusive
// to the client that flashes - and a RAM image. Every wait is on the printer's virtual clock.
#include "support/Check.hpp"
#include "support/FakeProbe.hpp"
#include "support/FakeRtt.hpp"
#include "support/HexFile.hpp"
#include "support/SearchedProbe.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/HexImage.hpp"
#include "uc_log/printer/Le32.hpp"
#include "uc_log/printer/Profile.hpp"
#include "uc_log/printer/TargetOp.hpp"
#include "uc_log/probe/Client.hpp"
#include "uc_log/probe/HostAndPort.hpp"
#include "uc_log/probe/ProbeFlash.hpp"
#include "uc_log/probe/ProbeTransport.hpp"
#include "uc_log/probe/ProfileSum.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <map>
#include <memory>
#include <mp-units/systems/si.h>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace uc_log::probe;
using namespace std::chrono_literals;
using uc_log::printer::Clock;
using uc_log_test_probe::FakeProbe;
using W      = HostWire;
namespace si = mp_units::si;

constexpr std::uint32_t ram = 0x2000'0000;

template<typename Exception,
         typename F>
bool throws(F&& f) {
    try {
        std::forward<F>(f)();
    } catch(Exception const&) { return true; } catch(...) {
        return false;   // another exception than the one expected
    }
    return false;
}

void hello() {
    FakeProbe probe;
    Client    client{probe.control(), "a test"};
    CHECK(client.welcome().session == 1 && client.welcome().serial == probe.serial
            && client.welcome().build == probe.build,
          "the welcome: session, serial, build");
    CHECK(probe.clients.size() == 1 && probe.clients[0] == "a test", "the probe knows who asked");
    Client second{probe.control(), std::string(100, 'n')};
    CHECK(second.welcome().session == 2, "a second client: its own session");
    CHECK(probe.clients[1].size() == Limit::name, "a long name is cut to what the probe takes");
}

void notThisProbe() {
    {
        FakeProbe probe;
        probe.hash = schemaHash ^ 1U;
        CHECK(throws<SchemaMismatch>([&] { Client const c{probe.control(), "t"}; }),
              "another schema hash: SchemaMismatch");
        CHECK(probe.requests == 0, "and no request was sent to it");
    }
    {
        FakeProbe probe;
        probe.notAProbe = true;
        bool mismatch{};
        bool link{};
        try {
            Client const c{probe.control(), "t"};
        } catch(SchemaMismatch const&) { mismatch = true; } catch(LinkError const&) {
            link = true;
        }
        CHECK(link && !mismatch, "another magic: a LinkError, not a schema mismatch");
    }
    {
        FakeProbe probe;
        probe.silent      = true;
        auto const before = Clock::now();
        CHECK(throws<LinkError>([&] { Client const c{probe.control(), "t", 700ms}; }),
              "a probe that takes the hello and says nothing: LinkError");
        CHECK(Clock::now() - before == 700ms, "after the timeout given, on the clock");
    }
    {
        FakeProbe probe;
        probe.gone = true;
        CHECK(throws<LinkError>([&] { Client const c{probe.control(), "t"}; }),
              "a closed connection: LinkError");
    }
}

void requests() {
    FakeProbe probe;
    probe.addRegion(ram, 0x100);
    Client client{probe.control(), "t"};

    CHECK(throws<Refused>([&] { client.call(W::CoreStatus{}); }), "before the attach: refused");
    auto const attached = client.call(
      W::Attach{.chip = Chip::rp2350, .core = 1, .speedCap = 25'000 * si::kilo<si::hertz>});
    CHECK(attached.dpidr == probe.dpidr && attached.cpuid == probe.cpuid
            && attached.speed == 25'000 * si::kilo<si::hertz>,
          "attached: DPIDR, CPUID, the speed capped");
    CHECK(probe.attaches != 0 && probe.lastAttach.core == 1, "the probe was asked for core 1");

    W::Access access{};
    access.ops.push_back(AccessOp{.kind = AccessKind::write, .address = ram + 4, .size = 3});
    access.ops.push_back(
      AccessOp{.kind = AccessKind::writeWord, .address = ram + 8, .value = 0x1122'3344});
    access.ops.push_back(AccessOp{.kind = AccessKind::read, .address = ram + 4, .size = 8});
    access.data         = {std::byte{0xA1}, std::byte{0xA2}, std::byte{0xA3}};
    auto const accessed = client.call(access);
    CHECK(accessed.data
            == (std::vector<std::byte>{std::byte{0xA1},
                                       std::byte{0xA2},
                                       std::byte{0xA3},
                                       std::byte{0},
                                       std::byte{0x44},
                                       std::byte{0x33},
                                       std::byte{0x22},
                                       std::byte{0x11}}),
          "one access: a write, a word write, and the read that sees both");

    CHECK(!client.call(W::CoreStatus{}).halted, "running");
    client.call(W::Halt{});
    CHECK(client.call(W::CoreStatus{}).halted, "halted");
    client.call(W::WriteRegister{.index = 15, .value = 0x1000'0201});
    probe.registers[0]  = 7;
    probe.registers[13] = 0x2000'1000;
    auto const values
      = client.call(W::ReadRegisters{.which = (1U << 0U) | (1U << 13U) | (1U << 15U)});
    CHECK(values.values == (std::vector<std::uint32_t>{7, 0x2000'1000, 0x1000'0201}),
          "three registers, lowest first");
    client.call(W::Go{});
    CHECK(!probe.halted, "go");
    client.call(W::ClearBreakpoints{});
    CHECK(probe.breakpointClears == 1, "breakpoints cleared");

    W::Reset reset{.kind = ResetKind::system, .haltAtVector = true, .low = Millis{0}, .before = {}};
    reset.before.push_back(WriteWord{.address = 0x400D'8000, .value = 1});
    client.call(reset);
    CHECK(probe.resets == 1 && probe.halted && probe.lastReset.before.size() == 1,
          "a reset that halts at the vector, its write before it");

    W::Transfer raw{};
    raw.ops.push_back(RawOp{.accessPort = false, .read = true, .address = 0, .data = 0});
    auto const transferred = client.call(raw);
    CHECK(transferred.answers.size() == 1 && transferred.answers[0].ack == 1
            && transferred.answers[0].data == probe.dpidr,
          "a raw transfer and its answer");
    client.call(W::Sequence{.bits = 8, .words = {0xFF}});
    CHECK(probe.sequences.size() == 1 && probe.sequences[0].bits == 8, "a raw sequence");

    auto const status = client.call(W::Status{});
    CHECK(status.attached && status.sessions == 1 && status.serial == probe.serial, "the status");
    client.call(W::Detach{});
    CHECK(!probe.attached && probe.detaches == 1, "detached");
}

void refusals() {
    FakeProbe probe;
    probe.addRegion(ram, 0x10);
    Client client{probe.control(), "t"};
    client.call(W::Attach{.chip = Chip::rp2350, .core = 0, .speedCap = 1000 * si::kilo<si::hertz>});

    W::Access access{};
    access.ops.push_back(AccessOp{.kind = AccessKind::read, .address = ram, .size = 4});
    access.ops.push_back(AccessOp{.kind = AccessKind::read, .address = 0x5000'0000, .size = 4});
    try {
        client.call(access);
        CHECK(false, "a read outside memory is refused");
    } catch(Refused const& e) {
        CHECK(e.why == Failure::accessFault && e.at == 1, "refused: why, and which operation");
        CHECK(std::string_view{e.what()}.contains("refused the access"),
              "its text says what the target did");
    }
    CHECK(!client.call(W::CoreStatus{}).halted, "the client lives on after a refusal");

    probe.refuseNext = Failure::noAnswer;
    CHECK(throws<Refused>([&] { client.call(W::Halt{}); }),
          "a target that stopped answering: refused");
    CHECK(throws<Refused>([&] { client.call(W::ReadRegisters{.which = 1}); }),
          "registers of a running core: refused");

    probe.attachFails = Failure::noPower;
    CHECK(throws<Refused>([&] {
              client.call(
                W::Attach{.chip = Chip::rp2350, .core = 0, .speedCap = 1000 * si::kilo<si::hertz>});
          }),
          "an attach that fails: refused");
}

void inOrder() {
    FakeProbe probe;
    probe.addRegion(ram, 0x40);
    Client client{probe.control(), "t"};
    client.call(W::Attach{.chip = Chip::rp2350, .core = 0, .speedCap = 1000 * si::kilo<si::hertz>});
    probe.setWord(ram, 0xAAAA'AAAA);
    probe.setWord(ram + 4, 0xBBBB'BBBB);

    auto const read = [](std::uint32_t address) {
        W::Access a{};
        a.ops.push_back(AccessOp{.kind = AccessKind::read, .address = address, .size = 4});
        return a;
    };
    // three asked before the first answer is read; the middle one is refused
    auto const t1 = client.send(read(ram));
    auto const t2 = client.send(read(0x6000'0000));
    auto const t3 = client.send(read(ram + 4));
    CHECK(client.receive<W::Access>(t1).data[0] == std::byte{0xAA}, "the first answer");
    CHECK(throws<Refused>([&] { client.receive<W::Access>(t2); }), "the second: refused");
    CHECK(client.receive<W::Access>(t3).data[0] == std::byte{0xBB}, "the third, after the refusal");
}

void dead() {
    {
        FakeProbe probe;
        Client    client{probe.control(), "t"};
        probe.wrongTag = true;
        CHECK(throws<LinkError>([&] { client.call(W::Status{}); }),
              "an answer to another request: LinkError");
        probe.wrongTag = false;
        CHECK(throws<LinkError>([&] { client.call(W::Status{}); }), "and the client stays dead");
        CHECK(probe.statusRequests == 1, "without asking the probe again");
    }
    {
        FakeProbe probe;
        Client    client{probe.control(), "t"};
        probe.wrongReply = true;
        CHECK(throws<LinkError>([&] { client.call(W::Status{}); }),
              "another kind of answer than the request has: LinkError");
    }
    {
        FakeProbe probe;
        Client    client{probe.control(), "t"};
        probe.silent      = true;
        auto const before = Clock::now();
        CHECK(throws<LinkError>([&] { client.call(W::Status{}, 300ms); }), "no answer: LinkError");
        CHECK(Clock::now() - before == 300ms, "after the request's timeout");
    }
    {
        FakeProbe probe;
        Client    client{probe.control(), "t"};
        probe.gone = true;
        CHECK(throws<LinkError>([&] { client.call(W::Status{}); }),
              "the connection closed: LinkError");
    }
}

void stream() {
    FakeProbe probe;
    Client    client{probe.control(), "t"};
    Client    other{probe.control(), "other"};
    client.openStream(probe.stream());
    auto const before = Clock::now();
    CHECK(!client.nextBlock(Clock::now() + 50ms).has_value(),
          "nothing told: nothing until the deadline");
    CHECK(Clock::now() - before == 50ms, "which is waited for on the clock");

    other.call(W::Attach{.chip = Chip::rp2350, .core = 0, .speedCap = 1000 * si::kilo<si::hertz>});
    other.call(
      W::Reset{.kind = ResetKind::system, .haltAtVector = false, .low = Millis{0}, .before = {}});
    probe.tell(W::SessionEvent{.session = 2, .what = SessionChange::resetEnd, .client = "other"});
    auto const first = client.nextBlock(Clock::now() + 50ms);
    CHECK(first && std::holds_alternative<W::TargetEvent>(first->body)
            && std::get<W::TargetEvent>(first->body).what == TargetChange::resetSeen,
          "the other client's reset is told: the core was reset");
    auto const second = client.nextBlock(Clock::now() + 50ms);
    CHECK(second && std::holds_alternative<W::SessionEvent>(second->body)
            && std::get<W::SessionEvent>(second->body).client == "other" && first
            && second->at > first->at,
          "then whose doing it was, later on the probe's time");
    CHECK(client.call(W::Status{}).sessions == 2, "the control channel works beside it");
}

// The probe's settings and its restart, as requests; and what a client of another schema is told to do.
void settingsAndReboot() {
    FakeProbe probe;
    Client    client{probe.control(), "t"};
    Client    other{probe.control(), "other"};
    other.openStream(probe.stream());

    W::ProbeSettings wanted{.hostname     = "bench-probe",
                            .mode         = AddressMode::fixed,
                            .address      = Ipv4{{192, 0, 2, 7}},
                            .prefix       = 24,
                            .gateway      = Ipv4{{192, 0, 2, 1}},
                            .swdClockMost = 12'500 * si::kilo<si::hertz>};
    auto const       written = client.call(W::SettingsWrite{.settings = wanted});
    CHECK(written.stored == wanted, "a write: the settings stored, as given");
    CHECK(written.running.swdClockMost == wanted.swdClockMost && written.running.hostname.empty(),
          "the SWD clock at once, the name not before a restart");
    CHECK(client.call(W::Settings{}) == written, "read: the same");

    auto bad     = wanted;
    bad.hostname = "";
    try {
        client.call(W::SettingsWrite{.settings = bad});
        CHECK(false, "an empty name is refused");
    } catch(Refused const& e) {
        CHECK(e.why == Failure::badSetting
                && e.at == static_cast<std::uint8_t>(SettingField::hostname),
              "refused: which field");
        CHECK(std::string_view{e.what()}.contains("writing the probe's settings")
                && std::string_view{e.what()}.contains("does not take this setting"),
              "its text says what was asked and why not");
    }
    CHECK(client.call(W::Settings{}).stored == wanted, "and nothing stored of it");

    client.call(W::Reboot{});
    CHECK(probe.reboots == 1, "a reboot: asked");
    auto const        told    = other.nextBlock(Clock::now() + 50ms);
    auto const* const restart = told ? std::get_if<W::ProbeRestart>(&told->body) : nullptr;
    CHECK(restart != nullptr && restart->why == Restart::asked
            && restart->session == client.welcome().session,
          "the other client's stream: the probe restarts, at whose asking");

    // a probe of another schema: the text says how both come to speak the same again, naming no product's tool
    probe.hash = schemaHash ^ 1U;
    try {
        Client const c{probe.control(), "t"};
        CHECK(false, "another schema: no client");
    } catch(SchemaMismatch const& e) {
        std::string_view const text{e.what()};
        CHECK(text.contains("update the probe's firmware or this program")
                && text.contains("same uc_log") && !text.contains("probe_update"),
              "the mismatch says to update either side, without naming a product's tool");
    }
}

// ---- the transport
// the core a device name means to a probe; -1: a name it does not know
constexpr int coreOf(std::string_view device) {
    auto const target = targetOf(device);
    return target ? int{target->core} : -1;
}

struct FakeConnector {
    static inline FakeProbe*    probe = nullptr;
    static inline std::string*  host  = nullptr;   // the last host asked for, into the bench's
    static inline std::uint16_t controlPortAsked{};
    static inline std::uint16_t streamPortAsked{};

    static std::unique_ptr<Channel> control(std::string const& h,
                                            std::uint16_t      port) {
        *host            = h;
        controlPortAsked = port;
        return probe->control();
    }

    static std::unique_ptr<Channel> stream(std::string const& /*host*/,
                                           std::uint16_t port) {
        streamPortAsked = port;
        return probe->stream();
    }
};

using Transport = BasicProbeTransport<FakeConnector>;

struct Bench {
    FakeProbe                probe{};
    std::vector<std::string> said{};
    std::vector<std::string> errors{};   // what the transport() says as errors
    std::string              host{};     // the host the transport asked its connector for
    std::string              address{"192.0.2.7"};   // what the transport is given

    Bench() {
        probe.addRegion(ram, 0x8000);
        FakeConnector::probe = &probe;
        FakeConnector::host  = &host;
    }

    Transport transport(std::string const& device = "RP2350_M33_0",
                        std::uint32_t      speed  = 4000) {
        return Transport{device,
                         speed,
                         Transport::Connection{.host = address},
                         [this](std::string_view m) { said.emplace_back(m); },
                         [this](std::string_view m) { errors.emplace_back(m); }};
    }

    /// The same on the heap: a connection a case makes and ends when it wants.
    std::unique_ptr<Transport> connect() {
        return std::make_unique<Transport>(
          "RP2350_M33_0",
          4000U,
          Transport::Connection{.host = address},
          [this](std::string_view m) { said.emplace_back(m); },
          [](std::string_view) {});
    }
};

// how many of `texts` contain `needle`
std::size_t countOf(std::vector<std::string> const& texts,
                    std::string_view                needle) {
    return static_cast<std::size_t>(
      std::ranges::count_if(texts, [&](std::string const& t) { return t.contains(needle); }));
}

void transportConnects() {
    Bench bench;
    {
        auto t = bench.transport("RP2350_M33_1", 12'000);
        CHECK(bench.host == "192.0.2.7"
                && FakeConnector::controlPortAsked == uc_log::probe::controlPort,
              "it connects to the host given, on a probe's control port");
        CHECK(bench.probe.clients.size() == 1 && bench.probe.clients[0] == "uc_log_printer",
              "says who it is");
        CHECK(bench.probe.attaches != 0 && bench.probe.lastAttach.chip == Chip::rp2350
                && bench.probe.lastAttach.core == 1
                && bench.probe.lastAttach.speedCap == 12'000 * si::kilo<si::hertz>,
              "and attaches: the chip and core of the device name, the speed as the cap");
        CHECK(bench.said.size() == 1
                && bench.said[0]
                     == "Kvasir probe 00C0FFEE (fake build): DPIDR 0x4c013477, CPUID 0x411fd210, SWCLK "
                        "12000 kHz",
              "one line about the probe and the target");
        CHECK(t.serialNumber() == bench.probe.serial, "the probe's serial number");
        t.checkConnected();
        bench.probe.attached = false;
        CHECK(throws<std::runtime_error>([&] { t.checkConnected(); }),
              "a probe that lost the target: said");
    }
    CHECK(throws<std::runtime_error>([&] { auto t = bench.transport("ATSAMD21G18A"); }),
          "a device a probe does not know: refused by name");
    {
        bench.address = "192.0.2.7:4100";
        auto t        = bench.transport();
        CHECK(bench.host == "192.0.2.7" && FakeConnector::controlPortAsked == 4100,
              "an address with a port behind a colon: that host, that control port");
    }
    {
        bench.address = "2001:db8::7";
        auto t        = bench.transport();
        CHECK(bench.host == "2001:db8::7"
                && FakeConnector::controlPortAsked == uc_log::probe::controlPort,
              "more colons than one are an IPv6 address: taken whole, on a probe's own port");
    }
    {
        bench.address = "[2001:db8::7]:4100";
        auto t        = bench.transport();
        CHECK(
          bench.host == "2001:db8::7" && FakeConnector::controlPortAsked == 4100,
          "an IPv6 address in brackets with a port: the address without them, that control port");
    }
    for(char const* const bad : {"192.0.2.7:",
                                 "192.0.2.7:x",
                                 "192.0.2.7:41x",
                                 "192.0.2.7:0",
                                 "192.0.2.7:65535",
                                 "192.0.2.7:65536",
                                 "192.0.2.7:-1",
                                 "[2001:db8::7]:65535",
                                 "[2001:db8::7",
                                 "[2001:db8::7]x"})
    {
        bench.address = bad;
        CHECK(throws<std::runtime_error>([&] { auto t = bench.transport(); }),
              "what stands behind the colon is no port a probe's pair can begin at: refused");
    }
    bench.address           = "192.0.2.7";
    bench.probe.attachFails = Failure::noAnswer;
    CHECK(throws<Refused>([&] { auto t = bench.transport(); }),
          "no target: the transport is not built");
    CHECK(Transport::listProbes().empty(), "a connector without a search lists nothing");
    static_assert(coreOf("RP2350_M33_0") == 0 && coreOf("RP2350_M33_1") == 1
                  && coreOf("RP2040_M0_0") == -1);
}

// ---- the debug key: from a file to the Attach, never into a message

struct KeyFile {
    static inline unsigned made{};   // each its own file
    std::filesystem::path  path{
      std::filesystem::temp_directory_path()
      / ("uc_log_probe_key_" + std::to_string(::getpid()) + "_" + std::to_string(++made))};

    explicit KeyFile(std::string_view text) { std::ofstream{path} << text; }

    KeyFile(KeyFile const&)            = delete;
    KeyFile& operator=(KeyFile const&) = delete;

    ~KeyFile() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

void transportDebugKey() {
    constexpr DebugKey key{0x0F0E, 0x0D0C, 0x0B0A, 0x0908, 0x0706, 0x0504, 0x0302, 0x0100};
    Bench              bench;
    auto const         attach = [&](std::string const& keyFile) {
        return Transport{
          "RP2350_M33_0",
          4000,
          Transport::Connection{.host = bench.address, .debugKeyFile = keyFile},
          [&](std::string_view m) { bench.said.emplace_back(m); },
          [](std::string_view) {}
        };
    };
    auto const failure = [&](std::string const& keyFile) -> std::optional<Failure> {
        try {
            attach(keyFile);
        } catch(Refused const& e) { return e.why; }
        return std::nullopt;
    };
    {
        auto t = attach("");
        CHECK(!bench.probe.lastAttach.debugKey, "no file: no key in the Attach");
    }
    KeyFile const right{"0x0100030205040706 0908 0B0A 0D0C 0F0E\n"};
    bench.said.clear();
    {
        auto t = attach(right.path.string());
        CHECK(bench.probe.lastAttach.debugKey == key,
              "the file's number, KEYn_0 its lowest 16 bits, is the Attach's key");
        CHECK(bench.said.size() == 1 && bench.said[0].ends_with(", debug key entered")
                && !bench.said[0].contains("0F0E") && !bench.said[0].contains("0f0e"),
              "the connection line says a key was entered, never which");
    }
    bench.probe.lockedBy = key;
    CHECK(!failure("") && !bench.probe.lastAttach.debugKey,
          "a client without a key: attached by the key the probe holds since the one before opened "
          "the chip");
    KeyFile const wrong{"01000302050407060908 0B0A 0D0C 0F0F"};
    CHECK(failure(wrong.path.string()) == Failure::locked, "another key: Failure::locked");
    CHECK(
      bench.probe.heldKey == key && !failure(""),
      "a key that did not open the chip is not kept: the one before goes back in for the others");
    bench.probe.restart();
    CHECK(failure("") == Failure::locked,
          "a probe that holds no key, a locked chip, a client without one: Failure::locked");
    CHECK(failure(wrong.path.string()) == Failure::locked && !bench.probe.heldKey,
          "another key: Failure::locked, and nothing held");
    CHECK(!failure(right.path.string()) && bench.probe.heldKey == key,
          "its key: attached, and held");
    std::string said;
    try {
        attach(wrong.path.string() + ".gone");
    } catch(std::runtime_error const& e) { said = e.what(); }
    CHECK(said.contains("cannot be read"), "a file that is gone: said by its path");
    KeyFile const bad{"0x0100030205040706 0908 0B0A 0D0C 0F0E 77"};
    said.clear();
    try {
        attach(bad.path.string());
    } catch(std::runtime_error const& e) { said = e.what(); }
    CHECK(said.contains("holds no debug key") && !said.contains("0F0E"),
          "a file that holds no key: said why, not what it holds");
}

// ---- probes found on the network: a search on the printer's virtual time

std::vector<std::byte> toVector(std::span<std::byte const> bytes) {
    return {bytes.begin(), bytes.end()};
}

// Probes that answer a question: each `delay` after it, once or twice, from its address; and datagrams that are no
// answer to it.
struct FakeNet {
    struct Answerer {
        std::string               address{};
        FoundProbe                probe{};
        std::chrono::milliseconds delay{};
        unsigned                  times{1};
    };

    struct Pending {
        Clock::time_point      at{};
        std::string            from{};
        std::vector<std::byte> bytes{};
    };

    std::vector<Answerer> answerers{};
    std::vector<Pending>
                       extra{};   // sent whatever is asked: garbage, at its time after the question
    std::vector<AskAt> asked{};
    std::vector<Pending> queue{};

    void send(AskAt const&               at,
              std::span<std::byte const> bytes) {
        asked.push_back(at);
        queue.clear();   // what came for an earlier question is gone with its search
        auto const now = Clock::now();
        for(auto const& a : answerers) {
            auto const answer
              = uc_log_test_probe::answerOf(uc_log_test_probe::serviceOf(a.probe), bytes);
            if(answer.empty()) { continue; }
            for(unsigned i = 0; i != a.times; ++i) {
                queue.push_back(Pending{.at    = now + a.delay + std::chrono::milliseconds{i},
                                        .from  = a.address,
                                        .bytes = answer});
            }
        }
        for(auto e : extra) {
            e.at += now.time_since_epoch();
            queue.push_back(std::move(e));
        }
        std::ranges::sort(queue, {}, &Pending::at);
    }

    std::optional<Datagram> receive(std::span<std::byte> into,
                                    Clock::time_point    deadline) {
        if(queue.empty() || queue.front().at > deadline) {
            Clock::sleep_until(deadline);
            return std::nullopt;
        }
        auto next = std::move(queue.front());
        queue.erase(queue.begin());
        Clock::sleep_until(next.at);
        auto const size = std::min(next.bytes.size(), into.size());
        std::ranges::copy(std::span{next.bytes}.first(size), into.begin());
        return Datagram{.from = next.from, .size = next.bytes.size()};
    }
};

struct FakeDatagrams final : DatagramPort {
    static inline FakeNet* net = nullptr;   // the search's network, set by the case

    void send(AskAt const&               at,
              std::span<std::byte const> bytes) override {
        net->send(at, bytes);
    }

    std::optional<Datagram> receive(std::span<std::byte> into,
                                    Clock::time_point    deadline) override {
        return net->receive(into, deadline);
    }
};

struct SearchConnector : FakeConnector {
    static std::unique_ptr<DatagramPort> datagrams() { return std::make_unique<FakeDatagrams>(); }

    static std::vector<AskAt> searchAt() { return {AskAt{}}; }
};

using SearchingTransport = BasicProbeTransport<SearchConnector>;

FoundProbe probeOf(std::uint32_t    serial,
                   std::string_view name,
                   std::uint64_t    hash = schemaHash) {
    return FoundProbe{
      .name        = std::string{name},
      .controlPort = 15373,
      .info        = discovery::ProbeInfo{.schemaHash = hash,
                                 .serial     = serial,
                                 .streamPort = 15374,
                                 .build      = Text<discovery::buildBytes>::of("fake build")}
    };
}

void search() {
    FakeNet net;
    FakeDatagrams::net = &net;
    net.answerers      = {
      {.address = "192.0.2.21",
       .probe   = probeOf(0x5100'0001, "probe-51000001"),
       .delay   = 5ms,
       .times   = 2},
      {.address = "192.0.2.22",
       .probe   = probeOf(0x5100'0002, "probe-51000002", 0x1234),
       .delay   = 30ms},
      {.address = "192.0.2.23", .probe = probeOf(0x5100'0003, "late"), .delay = 1500ms},
    };
    // what is no answer: noise, a question (another printer's search), an answer cut short, one with a byte more, and
    // another service's announcement
    std::vector<std::byte> question;
    slook::StdLookup       another{
      [&](std::optional<slook::Endpoint> const&, std::span<std::byte const> datagram) {
          question = toVector(datagram);
          return true;
      }};
    another.findServices("#", [](slook::StdService const&, slook::Endpoint const&) {});
    auto const full
      = uc_log_test_probe::answerOf(uc_log_test_probe::serviceOf(probeOf(0x5100'0005, "cut")),
                                    question);
    CHECK(full.size() > 20, "an answer to cut");
    slook::StdService foreign{};
    foreign.name = "bench.page";
    foreign.port = 80;
    auto longer  = full;
    longer.push_back(std::byte{0});
    net.extra = {
      {.at = Clock::time_point{2ms}, .from = "192.0.2.30", .bytes = {std::byte{1}, std::byte{2}}},
      {.at = Clock::time_point{3ms}, .from = "192.0.2.31", .bytes = question},
      {.at    = Clock::time_point{4ms},
       .from  = "192.0.2.32",
       .bytes = toVector(std::span{full}.first(20))},
      {.at = Clock::time_point{6ms}, .from = "192.0.2.33", .bytes = longer},
      {.at    = Clock::time_point{7ms},
       .from  = "192.0.2.34",
       .bytes = uc_log_test_probe::answerOf(foreign, question)},
    };

    auto const begin  = Clock::now();
    auto const listed = SearchingTransport::listProbes();
    CHECK(Clock::now() - begin == SearchingTransport::searchWait,
          "the search waits its time on the printer's clock, and no longer");
    CHECK(net.asked.size() == 1 && net.asked[0].address == "239.255.13.37"
            && net.asked[0].port == 7331,
          "one question, to slook's group and port");
    CHECK(listed.size() == 2,
          "two probes: one answered twice, the late and broken ones are not listed");
    if(listed.size() == 2) {
        CHECK(listed[0].serialNumber == 0x5100'0001U && listed[0].nickName == "probe-51000001"
                && listed[0].product == "Kvasir probe at 192.0.2.21" && !listed[0].onUsb,
              "the first: its serial number, its name as the nickname, where it is");
        CHECK(listed[1].serialNumber == 0x5100'0002U
                && listed[1].product == "Kvasir probe at 192.0.2.22, another protocol",
              "the second: built from another Wire.hpp, said so");
    }

    Bench      bench;
    auto const connect = [&](std::string const& name) {
        return SearchingTransport{"RP2350_M33_0",
                                  4000,
                                  SearchingTransport::Connection{.probe = name},
                                  [&](std::string_view m) { bench.said.emplace_back(m); },
                                  [](std::string_view) {}};
    };
    for(auto const* name : {"probe-51000002", "1358954498", "51000002", "0x51000002"}) {
        auto const at = Clock::now();
        auto       t  = connect(name);
        CHECK(
          bench.host == "192.0.2.22" && FakeConnector::controlPortAsked == 15373,
          "--probe by name, decimal or hexadecimal serial number: that probe's address and port");
        CHECKF(Clock::now() - at == SearchingTransport::searchWait,
               "%s: the search waits its whole time though the probe it names answered early - "
               "another may answer to that name too",
               name);
    }
    std::string said;
    CHECK(throws<LinkError>([&] { auto t = connect(""); }),
          "two answer and none is named: refused");
    CHECK(throws<LinkError>([&] { auto t = connect("nobody"); }),
          "a name nobody answers to: refused");
    // 8 decimal digits: one probe's serial number in decimal and another's in hexadecimal
    auto const ambiguous = net.answerers;
    net.answerers        = {
      {.address = "192.0.2.41",  .probe = probeOf(12'345'678,     "decimal"),  .delay = 5ms},
      {.address = "192.0.2.42", .probe = probeOf(0x1234'5678, "hexadecimal"), .delay = 20ms},
    };
    said.clear();
    try {
        auto t = connect("12345678");
    } catch(LinkError const& e) { said = e.what(); }
    CHECK(said.contains("names 2 Kvasir probes"),
          "a name that names two probes: refused, though the first answered early");
    CHECK(!throws<LinkError>([&] { auto t = connect("0x12345678"); }) && bench.host == "192.0.2.42",
          "with 0x it is the hexadecimal one");
    // a name that is one probe's name and another's serial number, in hexadecimal or in decimal: the probe whose name
    // it is answers first, and the search still waits for the other
    auto const answerer = [](std::string               address,
                             std::uint32_t             serial,
                             std::string_view          name,
                             std::chrono::milliseconds delay) {
        return FakeNet::Answerer{.address = std::move(address),
                                 .probe   = probeOf(serial, name),
                                 .delay   = delay};
    };
    net.answerers = {answerer("192.0.2.43", 0x5100'0007, "deadbeef", 5ms),
                     answerer("192.0.2.44", 0x5100'0008, "3735928559", 10ms),
                     answerer("192.0.2.45", 0xDEAD'BEEF, "probe-deadbeef", 20ms)};
    for(auto const* name : {"deadbeef", "3735928559"}) {
        said.clear();
        try {
            auto t = connect(name);
        } catch(LinkError const& e) { said = e.what(); }
        CHECKF(said.contains("names 2 Kvasir probes"),
               "%s: one probe's name and another's serial number - refused",
               name);
    }
    // a host name two probes were given in their settings: the first answers early, the search waits for the second
    net.answerers = {answerer("192.0.2.46", 0x5100'0009, "lab", 5ms),
                     answerer("192.0.2.47", 0x5100'000A, "lab", 400ms)};
    said.clear();
    try {
        auto t = connect("lab");
    } catch(LinkError const& e) { said = e.what(); }
    CHECK(said.contains("names 2 Kvasir probes"),
          "a name two probes' settings gave both: refused, though the first answered early");
    // a probe whose info this program does not know: listed by its name and address, and reached there - its hello says
    // what is wrong with it
    net.answerers = {
      {.address = "192.0.2.48",     .probe = FoundProbe{.name = "newer", .controlPort = 15373}},
      {.address = "192.0.2.49", .probe = FoundProbe{.name = "newer too", .controlPort = 15373}}
    };
    auto const newer = SearchingTransport::search();
    CHECK(newer.size() == 2 && newer[0].name == "newer" && newer[0].otherSchema()
            && newer[0].serialText().empty() && names("newer", newer[0]) && !names("0", newer[0])
            && !names("00000000", newer[0]),
          "two probes, no serial number: found by name alone");
    net.answerers = ambiguous;
    net.answerers.resize(1);
    net.extra.clear();
    {
        auto t = connect("");
        CHECK(bench.host == "192.0.2.21", "the only one that answers");
    }
    net.answerers.clear();
    said.clear();
    try {
        auto t = connect("");
    } catch(LinkError const& e) { said = e.what(); }
    CHECK(said.contains("no Kvasir probe answered"), "nothing answers: said so");
    FakeDatagrams::net = nullptr;
}

void transportMemory() {
    Bench bench;
    auto  t = bench.transport();
    for(std::uint32_t i = 0; i != 0x8000; i += 4) {
        bench.probe.setWord(ram + i, 0xC000'0000U + i);
    }

    std::vector<std::byte> block(10'000);
    auto const             before = bench.probe.accesses;
    t.readMemory(ram + 4, block);
    CHECK(bench.probe.accesses - before == 3, "10000 bytes: three requests of at most 4096");
    bool same = true;
    for(std::size_t i = 0; i != block.size(); ++i) {
        std::uint32_t const address = ram + 4 + static_cast<std::uint32_t>(i);
        same                        = same
                                   && block[i]
                                        == static_cast<std::byte>((0xC000'0000U + ((address - ram) & ~3U))
                                                                  >> (8U * (address & 3U)));
    }
    CHECK(same, "every byte in its place");

    std::vector<std::byte> big(40'000);
    CHECK(throws<Refused>([&] { t.readMemory(ram, big); }),
          "a read that runs out of memory: refused");
    std::array<std::byte, 4> word{};
    t.readMemory(ram + 8, word);
    CHECK(word[0] == std::byte{8} && word[3] == std::byte{0xC0},
          "and the next read gets its own answer (the answers behind the refusal were taken)");

    std::vector<std::byte> data(5000);
    for(std::size_t i = 0; i != data.size(); ++i) { data[i] = static_cast<std::byte>(i * 7U); }
    t.writeMemory(ram + 0x1001, data);
    bool written = true;
    for(std::size_t i = 0; i != data.size(); ++i) {
        std::array<std::byte, 1> b{};
        if(i % 997 == 0) {
            t.readMemory(ram + 0x1001 + static_cast<std::uint32_t>(i), b);
            written = written && b[0] == data[i];
        }
    }
    CHECK(written, "5000 bytes written in two requests, read back");

    t.writeWord(0x4000'0010, 0x55AA'1234);
    CHECK(!bench.probe.wordWrites.empty() && bench.probe.wordWrites.back().address == 0x4000'0010
            && bench.probe.wordWrites.back().value == 0x55AA'1234,
          "a word write is one 32-bit access");

    // DHCSR's reset flag: once, through the reader's own kind of read
    bench.probe.coreReset();
    std::array<std::byte, 4> dhcsr{};
    t.readMemory(FakeProbe::dhcsrAddress, dhcsr);
    CHECK((std::to_integer<unsigned>(dhcsr[3]) & 2U) != 0, "S_RESET_ST after a reset");
    CHECK(!t.isHalted(), "isHalted() in between does not take it");
    t.readMemory(FakeProbe::dhcsrAddress, dhcsr);
    CHECK((std::to_integer<unsigned>(dhcsr[3]) & 2U) == 0, "and gone at the next read");
}

void transportCore() {
    Bench bench;
    auto  t = bench.transport();
    CHECK(!t.isHalted(), "running");
    t.halt();
    CHECK(t.isHalted() && bench.probe.halted, "halted");
    bench.probe.registers[15] = 0x1000'0400;
    CHECK(t.readRegister(Transport::CoreRegister::pc) == 0x1000'0400, "the program counter");
    t.writeRegister(Transport::CoreRegister::msp, 0x2000'8000);
    CHECK(bench.probe.registers[17] == 0x2000'8000, "MSP written");
    t.go();
    CHECK(!t.isHalted(), "go");
    CHECK(throws<Refused>([&] { static_cast<void>(t.readRegister(Transport::CoreRegister::sp)); }),
          "a register of a running core: refused");
    t.clearAllBreakpoints();
    CHECK(bench.probe.breakpointClears == 1, "breakpoints cleared");
    t.stopRtt();
}

void transportResets() {
    Bench bench;
    auto  t = bench.transport();
    t.setPreResetCommands({
      JLink::MemoryWrite{.address = 0x400D'8000, .value = 0x8000'0000}
    });
    t.resetTarget();
    CHECK(bench.probe.resets != 0 && bench.probe.lastReset.kind == ResetKind::system
            && !bench.probe.lastReset.haltAtVector && !bench.probe.halted,
          "resetTarget: SYSRESETREQ, the core runs");
    CHECK(bench.probe.lastReset.before.size() == 1
            && bench.probe.lastReset.before[0].value == 0x8000'0000,
          "the pre-reset write goes with it");
    t.setResetType(2);
    t.resetTarget();
    CHECK(bench.probe.lastReset.kind == ResetKind::line && !bench.probe.lastReset.haltAtVector
            && bench.probe.lastReset.low == Millis{20} && !bench.probe.halted,
          "reset type 2: the reset line, the core runs");
    t.setResetType(0);
    t.pulseResetPin();
    CHECK(bench.probe.lastReset.kind == ResetKind::line && bench.probe.resets == 3,
          "pulseResetPin: the line, whatever the reset type");
    // a line that is not wired to the chip: the pulse resets nothing, the two debug wires do
    bench.probe.lineWired = false;
    t.pulseResetPin();
    CHECK(bench.probe.lastReset.kind == ResetKind::debug && bench.probe.resets == 5,
          "no reset by the line: the same over the debug wires");
    t.pulseResetPin();
    CHECK(countOf(bench.errors, "the pulse of the probe's reset line did not reset the target") == 1
            && bench.probe.resets == 7,
          "said once");
    CHECK(throws<std::runtime_error>([&] {
              t.setPreResetCommands(std::vector<JLink::MemoryWrite>(Limit::resetWrites + 1));
          }),
          "more pre-reset writes than a probe takes: refused");
}

// `bytes` count on from `from`
bool counting(std::span<std::byte const> bytes,
              std::uint8_t               from) {
    for(std::size_t i = 0; i != bytes.size(); ++i) {
        if(bytes[i] != static_cast<std::byte>(static_cast<std::uint8_t>(from + i))) {
            return false;
        }
    }
    return true;
}

// RTT by the probe's own reading (uc_log/probe/ProbeRtt.hpp), as the reader has it from the transport: a control block
// with two up rings and a down ring in the fake probe's target, a new connection for every source (as the reader makes
// one for every session), and the printer's place in the probe's stream kept across them.
struct PumpBench {
    using Source = uc_log::printer::RttSource<Transport>;

    static constexpr std::uint32_t                         block     = ram + 0x1000;
    static constexpr std::uint32_t                         epoch     = ram + 0x0F00;
    static constexpr std::uint32_t                         announced = ram + 0x0E00;
    static constexpr std::array<uc_log::test::RingSpec, 2> up{
      uc_log::test::RingSpec{.buffer   = ram + 0x2000,
                             .size     = 2048,
                             .name     = ram + 0x4000,
                             .nameText = "log"},
      uc_log::test::RingSpec{.buffer = ram + 0x3000, .size = 256}
    };
    static constexpr std::array<uc_log::test::RingSpec, 1> down{
      uc_log::test::RingSpec{.buffer = ram + 0x3800, .size = 32}
    };

    Bench                        bench{};
    uc_log::test::FakeMemory     memory{bench.probe.regions.at(ram), ram};
    uc_log::test::FakeRttBlock   rtt{memory, block, up, down};
    std::vector<std::string>     said{};
    std::vector<std::string>     errors{};
    PumpResume                   resume{};         // the printer's place in the probe's stream
    std::optional<std::uint32_t> epochAt{epoch};   // nullopt: an image without an RTT epoch
    std::unique_ptr<Transport>   transport{};
    std::unique_ptr<Source>      source{};
    std::array<std::byte, 4096>  big{};
    std::array<std::byte, 512>   small{};
    std::uint8_t                 next{};   // the byte the firmware logs next into ring 0
    std::uint8_t                 read{};   // the byte the reader gets next from ring 0

    /// The connection ends, and its source with it.
    void close() {
        source.reset();
        transport.reset();
    }

    /// A new connection, and the source on it; false: the probe finds no block at `at`.
    bool open(std::uint32_t at = block) {
        close();
        transport = bench.connect();
        source    = transport->openPump(
          at,
          3,
          epochAt,
          announced,
          [this](std::uint32_t address, std::span<std::byte> out) {
              transport->readMemory(address, out);
              return true;
          },
          [this](std::string_view m) { said.emplace_back(m); },
          [this](std::string_view m) { errors.emplace_back(m); },
          resume);
        return source != nullptr;
    }

    // `count` bytes into up ring 0, counting on
    bool log(std::size_t count) {
        std::vector<std::byte> bytes;
        for(std::size_t i = 0; i != count; ++i) {
            bytes.push_back(static_cast<std::byte>(next));
            next = static_cast<std::uint8_t>(next + 1U);
        }
        return rtt.produce(0, bytes);
    }

    [[nodiscard]] std::array<std::span<std::byte>,
                             2>
    outs() {
        return {big, small};
    }

    /// `bytes` are the `count` bytes of ring 0 the reader gets next: every byte the firmware logged, once, in order.
    bool got(std::span<std::byte const> bytes,
             std::size_t                count) {
        if(bytes.size() != count) { return false; }
        for(auto const b : bytes) {
            if(b != static_cast<std::byte>(read)) { return false; }
            read = static_cast<std::uint8_t>(read + 1U);
        }
        return true;
    }
};

void transportPorts() {
    PumpBench b;
    b.bench.address = "192.0.2.7:4100";
    CHECK(b.open() && b.bench.host == "192.0.2.7" && FakeConnector::controlPortAsked == 4100
            && FakeConnector::streamPortAsked == 4101,
          "an address with a port: the control channel from it, the stream from the port above it");
}

void transportPump() {
    PumpBench b;
    auto&     probe = b.bench.probe;
    CHECK(!b.open(PumpBench::block + 0x40), "no block where the probe looks: no source");
    CHECK(b.resume.token == 0 && !probe.lastRttOpen.resume.has_value(),
          "and no place in its stream, nor one named");
    CHECK(b.open(), "the block's: a source");
    if(!b.source) { return; }
    CHECK(
      probe.lastRttOpen.announced == PumpBench::announced,
      "the probe is told the announced-reset block: it listens there while the printer is away");
    CHECK(FakeConnector::streamPortAsked == uc_log::probe::streamPort,
          "its stream from a probe's stream port");
    auto const started = b.source->started();
    CHECK(started.isRunning == 1 && started.numUpBuffers == 2 && started.numDownBuffers == 1,
          "the rings as the block describes them");
    CHECK(b.source->upSize(0) == 2048 && b.source->upSize(1) == 256 && b.source->upSize(2) == 0,
          "their sizes");
    CHECK(b.source->sessionEpoch() == std::optional<std::uint32_t>{0} && !b.source->staleSkipped(),
          "fenced by the image's epoch");
    auto const name = b.source->rttBufferDesc(false, 0);
    CHECK(name && name->name == "log" && name->size == 2048 && !name->isDown,
          "a ring's name, read from the target");
    auto const unnamed = b.source->rttBufferDesc(true, 0);
    CHECK(unnamed && unnamed->name.empty() && unnamed->isDown && unnamed->size == 32,
          "a ring without one");
    CHECK(!b.source->rttBufferDesc(false, 2), "a ring the block does not have");
    CHECK(b.resume.token != 0 && b.resume.block == PumpBench::block && probe.rttResumes == 0,
          "the printer has a place in the probe's stream, a new one");

    CHECK(b.log(300), "the firmware logs");
    std::array<std::byte, 10> other{};
    other.fill(std::byte{0x5A});
    CHECK(b.rtt.produce(1, other), "into both rings");
    auto passed = b.source->readPass(b.outs());
    CHECK(passed.size() == 2 && b.got(passed[0], 300) && passed[1].size() == 10
            && passed[1][9] == std::byte{0x5A},
          "a pass: each ring's bytes, in order");
    CHECK(b.source->status().numBytesTransferred == 310, "counted");
    CHECK(probe.acknowledgements != 0 && probe.blocksKept() == 0,
          "what is with the reader is acknowledged: the probe keeps none of it");
    passed = b.source->readPass(b.outs());
    CHECK(passed[0].empty() && passed[1].empty(), "a quiet target: an empty pass");

    CHECK(b.log(1000), "more than an out holds");
    std::array<std::byte, 600>                tight{};
    std::array<std::span<std::byte>, 2> const tightOuts{tight, b.small};
    Clock::sleep_for(uc_log::probe::ProbeRtt<
                     Transport>::acknowledgeEvery);   // (the pass's acknowledgement is due)
    passed = b.source->readPass(tightOuts);
    CHECK(b.got(passed[0], 600), "the out filled");
    CHECK(probe.blocksKept() == 0,
          "a block the reader has part of is acknowledged all the same: the printer has it");
    passed = b.source->readPass(tightOuts);
    CHECK(b.got(passed[0], 400), "the rest with the next pass");

    CHECK(b.rtt.produce(1, other), "a ring the reader gives no out");
    std::array<std::span<std::byte>, 2> const onlyLog{b.big, std::span<std::byte>{}};
    passed = b.source->readPass(onlyLog);
    CHECK(passed[1].empty(), "is not handed out");
    Clock::sleep_for(uc_log::probe::ProbeRtt<Transport>::acknowledgeEvery);
    passed = b.source->readPass(b.outs());
    CHECK(passed[1].empty() && probe.blocksKept() == 0,
          "and its bytes are not kept for later, here or on the probe");

    std::array<std::byte, 40> typed{};
    for(std::size_t i = 0; i != typed.size(); ++i) { typed[i] = static_cast<std::byte>(i); }
    CHECK(b.source->rttWrite(0, typed) == 31, "into the down ring: as many as it has room for");
    CHECK(counting(b.rtt.consume(0), 0), "and they arrive");
    CHECK(b.source->rttWrite(3, typed) == 0, "a down ring the block does not have takes none");

    CHECK(b.log(1500), "a ring nearly full");
    probe.refuseNext = Failure::busy;   // the probe has no room once: asked again
    passed           = b.source->drain(b.outs());
    CHECK(b.got(passed[0], 1500), "a drain: the ring whole, at once");
    CHECK(probe.rttDrains == 1, "by the probe's drain");

    // ---- a session's end, and the next session on its own connection
    CHECK(b.log(100), "logged right before the end");
    b.source->stop();
    CHECK(!probe.pumping() && probe.rttCloses == 1,
          "a stop: RTT closed on the probe, its pump stopped");
    auto const askedUntilTheStop = probe.requests;
    b.source->stop();
    CHECK(probe.requests == askedUntilTheStop, "a second stop asks the probe nothing");
    passed = b.source->drain(b.outs());
    CHECK(b.got(passed[0], 100), "what the close read is still handed out");
    CHECK(b.log(50), "what is logged behind the close");
    passed = b.source->readPass(b.outs());
    CHECK(passed[0].empty() && b.rtt.filled(b.rtt.upDescriptor(0)) == 50,
          "stays in the target's ring");
    CHECK(b.source->rttWrite(0, typed) == 0, "and nothing goes down any more");
    CHECK(!b.open(PumpBench::block + 0x40) && !probe.lastRttOpen.resume.has_value(),
          "another control block (another image): the place of this one is not named for it");
    CHECK(b.open() && probe.rttResumes == 1,
          "the next connection comes back to the printer's place");
    CHECK(probe.lastRttOpen.resume.has_value()
            && probe.lastRttOpen.resume.value_or(RttResume{}).token == b.resume.token,
          "by its token");
    if(!b.source) { return; }
    passed = b.source->readPass(b.outs());
    CHECK(b.got(passed[0], 50), "and reads what waited in the target");

    // ---- a connection that is cut with bytes on their way
    CHECK(b.log(900), "900 bytes logged");
    passed = b.source->readPass(tightOuts);
    CHECK(b.got(passed[0], 600), "600 of them are with the reader");
    probe.cut();
    CHECK(throws<LinkError>([&] { static_cast<void>(b.source->readPass(b.outs())); }),
          "when the connection is cut");
    CHECK(b.log(70), "the firmware logs on");
    CHECK(b.open() && probe.rttResumes == 2, "a new connection, the same place");
    if(!b.source) { return; }
    passed = b.source->readPass(b.outs());
    CHECK(b.got(passed[0], 370),
          "the 300 the reader did not have yet, none of the 600 it had, and what came since");
    CHECK(b.errors.empty(), "and nothing is reported lost");

    // ---- cut again, with blocks of the other ring behind one the reader has part of: that one goes on from where the
    // reader has it, then the others come, once
    {
        std::array<std::byte, 10>                 few{};
        std::array<std::span<std::byte>, 2> const fewOuts{few, b.small};
        CHECK(b.log(900) && b.rtt.produce(1, other),
              "900 bytes logged, and ten into the other ring");
        passed = b.source->readPass(tightOuts);
        CHECK(b.got(passed[0], 600) && passed[1].empty(),
              "600 of the 900 are with the reader; the other ring's ten wait behind the rest");
        CHECK(b.rtt.produce(1, other), "ten more into the other ring");
        passed = b.source->readPass(fewOuts);
        CHECK(b.got(passed[0], 10) && passed[1].empty(), "ten more");
        probe.cut();
        CHECK(b.open(), "a new connection");
        if(!b.source) { return; }
        passed = b.source->readPass(b.outs());
        CHECK(b.got(passed[0], 290), "the 290 the reader did not have");
        CHECK(passed[1].size() == 20, "and the other ring's twenty behind them, once");
        CHECK(b.errors.empty(), "nothing is reported lost");
    }

    // ---- the block's id gone and back (a boot ROM runs): the link's state says it
    b.rtt.clearId();
    static_cast<void>(b.source->readPass(b.outs()));
    CHECK(b.source->status().isRunning == 0, "the block gone: not running");
    b.rtt.writeId();
    static_cast<void>(b.source->readPass(b.outs()));
    CHECK(b.source->status().isRunning == 1, "back: running");

    // ---- a boot nobody announced: the epoch moves, the block is re-initialised, the new boot logs
    b.rtt.reinit(PumpBench::epoch);
    CHECK(b.log(20), "the new boot logs");
    passed = b.source->readPass(b.outs());
    CHECK(b.source->reinitSeen() && passed[0].empty(),
          "the boot is seen, and nothing read across it");
    auto const requests = probe.requests;
    passed              = b.source->drain(b.outs());
    CHECK(passed[0].empty() && probe.requests == requests,
          "a drain behind it asks the probe nothing: the session is over there");
    CHECK(b.open() && b.source && b.source->sessionEpoch() == std::optional<std::uint32_t>{2},
          "the next connection: the new boot's session, under its epoch");
    if(!b.source) { return; }
    passed = b.source->readPass(b.outs());
    CHECK(b.got(passed[0], 20), "from its first byte");

    // ---- a boot while the printer is away, with bytes of the old boot it did not have yet
    CHECK(b.log(40), "the old boot's last 40 bytes");
    std::array<std::byte, 10>                 few{};
    std::array<std::span<std::byte>, 2> const fewOuts{few, b.small};
    passed = b.source->readPass(fewOuts);
    CHECK(b.got(passed[0], 10), "10 of them are with the reader");
    probe.cut();
    b.close();
    b.rtt.reinit(PumpBench::epoch);
    CHECK(b.log(25), "the target boots and logs while no printer is connected");
    CHECK(b.open(), "the printer is back");
    if(!b.source) { return; }
    CHECK(b.source->sessionEpoch() == std::optional<std::uint32_t>{2},
          "its place stands in the old boot: what it hands out first is that boot's");
    passed = b.source->readPass(b.outs());
    CHECK(b.got(passed[0], 30), "first the 30 bytes of the old boot it did not have");
    CHECK(b.source->reinitSeen(), "and that boot's end: the source's too");
    CHECK(b.source->drain(b.outs())[0].empty(), "nothing of the new boot comes through it");
    CHECK(b.open() && b.source && b.source->sessionEpoch() == std::optional<std::uint32_t>{4},
          "the next connection is the new boot's");
    if(!b.source) { return; }
    passed = b.source->readPass(b.outs());
    CHECK(b.got(passed[0], 25), "from its first byte");
    CHECK(b.errors.empty(), "and still nothing is reported lost");

    // ---- a second client joins the running pump: it begins where the log stands
    {
        auto const               other2 = b.bench.connect();
        std::vector<std::string> otherErrors;
        PumpResume               otherPlace;
        auto                     joined = other2->openPump(
          PumpBench::block,
          3,
          PumpBench::epoch,
          std::nullopt,
          {},
          [](std::string_view) {},
          [&otherErrors](std::string_view m) { otherErrors.emplace_back(m); },
          otherPlace);
        CHECK(joined != nullptr && probe.rttClients() == 2, "a second client joins the pump");
        if(!joined) { return; }
        CHECK(otherPlace.token != 0 && otherPlace.token != b.resume.token, "at a place of its own");
        CHECK(throws<std::logic_error>([&] {
                  PumpResume third;
                  static_cast<void>(other2->openPump(
                    PumpBench::block,
                    3,
                    PumpBench::epoch,
                    std::nullopt,
                    {},
                    [](std::string_view) {},
                    [](std::string_view) {},
                    third));
              }),
              "one source a connection");
        CHECK(b.log(15), "15 bytes while both read");
        passed = b.source->readPass(b.outs());
        std::array<std::byte, 64>                 theirs{};
        std::array<std::span<std::byte>, 2> const theirOuts{theirs, std::span<std::byte>{}};
        auto const                                joinedGot = joined->readPass(theirOuts);
        CHECK(b.got(passed[0], 15) && joinedGot[0].size() == 15, "both get them");
        CHECK(otherErrors.empty() && b.errors.empty(),
              "and the one that joined is told of no hole: it knew from where it reads");
    }
    CHECK(probe.rttClients() == 1 && probe.pumping(),
          "the second gone: the pump reads on for the first");

    // ---- offsets outside a ring: the pass that meets them keeps the failure for the reader
    b.memory.put32(b.rtt.upDescriptor(1) + uc_log::printer::rtt_block::readOffsetField, 5000);
    static_cast<void>(b.source->readPass(b.outs()));
    auto const failure = b.source->takeFailure();
    CHECK(failure != nullptr, "said as a failure");
    CHECK(b.source->takeFailure() == nullptr, "once");
    b.memory.put32(b.rtt.upDescriptor(1) + uc_log::printer::rtt_block::readOffsetField, 0);
    CHECK(b.errors.empty(), "nothing was lost on the way");

    // ---- a block that does not reach this client (the probe's stream went by it): said, with how much
    CHECK(b.open(), "a source again");
    if(!b.source) { return; }
    probe.dropNextData = true;
    CHECK(b.log(40), "40 bytes the probe reads");
    passed = b.source->readPass(b.outs());
    CHECK(passed[0].empty(), "and this client does not get");
    b.read = static_cast<std::uint8_t>(b.read + 40);
    CHECK(b.log(10), "and 10 it does");
    passed = b.source->readPass(b.outs());
    CHECK(b.got(passed[0], 10) && b.errors.size() == 1 && b.errors[0].contains("ring 0: 40 bytes"),
          "the hole is said, the bytes behind it are handed out");
    b.errors.clear();

    // ---- a mark that never comes: the drain says so, and the connection ends with the session
    probe.marksLost = true;
    CHECK(throws<LinkError>([&] { static_cast<void>(b.source->drain(b.outs())); }),
          "a drain whose mark the stream does not bring: a LinkError");
    probe.marksLost = false;

    // ---- a probe that kept nothing: what the printer did not have yet is lost, and said
    CHECK(b.open(), "a source again");
    if(!b.source) { return; }
    CHECK(b.log(60), "60 bytes logged");
    passed = b.source->readPass(fewOuts);
    CHECK(b.got(passed[0], 10), "10 of them are with the reader");
    probe.cut();
    probe.keepsNothing     = true;
    auto const placeBefore = b.resume.token;
    CHECK(b.open() && b.resume.token != placeBefore, "the probe kept no place: a new one");
    // mutation: the place counted the bytes handed out, not the ring's offset behind them - the 40 bytes that went
    // by above were said a second time by this connection (the pump's session went on while the printer was away)
    CHECK(b.errors.size() == 1 && b.errors[0].contains("kept nothing for this printer")
            && b.errors[0].ends_with("is lost, 50 bytes"),
          "and the printer says that log is lost, and how much of it");
    b.errors.clear();
    if(!b.source) { return; }
    b.read = static_cast<std::uint8_t>(b.read + 50);
    CHECK(b.log(5), "what is logged now");
    passed = b.source->readPass(b.outs());
    CHECK(b.got(passed[0], 5), "it reads from where the log stands");

    // a place that is gone after a clean end loses nothing: no message
    b.source->stop();
    static_cast<void>(b.source->drain(b.outs()));
    CHECK(b.open() && b.errors.empty(),
          "after a session that ended at its close: nothing to report");
}

void transportWaits() {
    namespace op = uc_log::printer::target_op;
    Bench      bench;
    auto&      probe = bench.probe;
    auto       t     = bench.transport();
    auto const at    = ram + 0x100;
    auto const wait  = [&](op::WaitFor               what,
                           std::uint64_t             value,
                           std::chrono::milliseconds most,
                           std::uint64_t             mask = 0xFFFF) {
        return t.wait(op::Wait{.address = at,
                               .size    = 4,
                               .mask    = mask,
                               .what    = what,
                               .value   = value,
                               .most    = most});
    };
    probe.setWord(at, 0xAB00'1234);
    auto const start = Clock::now();

    auto const there = wait(op::WaitFor::equal, 0x1234, 10ms);
    CHECK(there.met && there.first == 0x1234 && there.last == 0x1234 && Clock::now() == start,
          "a value that is as waited for: answered at once, under the mask");
    CHECK(probe.waits.size() == 1 && probe.waits[0].address == at && probe.waits[0].size == 4
            && probe.waits[0].mask == 0xFFFF && probe.waits[0].what == WaitFor::equal
            && probe.waits[0].value == 0x1234 && probe.waits[0].timeout == Millis{10},
          "the wait as the probe is asked for it");

    auto const never = wait(op::WaitFor::equal, 0x9999, 10ms);
    CHECK(!never.met && never.first == 0x1234 && never.last == 0x1234
            && Clock::now() - start == 10ms,
          "a value that does not come: the answer when the time is over");

    // (the probe's waits have looked for 10 ms so far: 3 ms into the next one)
    probe.changes.push_back({.after = 13ms, .address = at, .value = 0xAB00'5678});
    auto const came = wait(op::WaitFor::changed, 0, 10ms);
    CHECK(came.met && came.first == 0x1234 && came.last == 0x5678 && Clock::now() - start == 13ms,
          "a value that changes under the wait: answered then, with what it was and is");
    CHECK(probe.waits.back().what == WaitFor::changed, "changed, as asked");

    CHECK(wait(op::WaitFor::notEqual, 0x1234, 0ms).met
            && probe.waits.back().what == WaitFor::notEqual,
          "not equal");
    CHECK(wait(op::WaitFor::below, 0x5679, 0ms).met && !wait(op::WaitFor::below, 0x5678, 0ms).met
            && probe.waits.back().what == WaitFor::below,
          "below: not the value itself");
    CHECK(wait(op::WaitFor::above, 0x5677, 0ms).met && !wait(op::WaitFor::above, 0x5678, 0ms).met
            && probe.waits.back().what == WaitFor::above,
          "above: not the value itself");
    CHECK(wait(op::WaitFor::equal, 0xAB00'5678, 0ms, 0xFFFF'FFFF).last == 0xAB00'5678,
          "the whole word under a whole mask");
    CHECK(Clock::now() - start == 13ms, "a wait of no time looks once");

    CHECK(throws<Refused>([&] {
              static_cast<void>(t.wait(op::Wait{.address = 0x6000'0000,
                                                .size    = 4,
                                                .mask    = 0xFFFF,
                                                .what    = op::WaitFor::changed,
                                                .value   = 0,
                                                .most    = 10ms}));
          }),
          "a value the target does not have: refused");
    CHECK(!t.wait(op::Wait{.address = at,
                           .size    = 1,
                           .mask    = 0xFF,
                           .what    = op::WaitFor::equal,
                           .value   = 0x79,
                           .most    = 0ms})
             .met,
          "the transport lives on behind a refusal; one byte of the word");

    auto const before = Clock::now();
    auto const longer = wait(op::WaitFor::equal, 0x9999, 3000ms);
    CHECK(!longer.met && Clock::now() - before == 3000ms,
          "a wait longer than a request has for its answer: the answer has the wait's time on top");
}

// The sum of a profile's blocks by itself: which blocks are its run's, and how many addresses it holds.
// ---- an address as a person writes it (HostAndPort.hpp): the printer's --host and the probe's tools

void hostAndPortTexts() {
    using uc_log::probe::hostAndPort;
    auto const reads
      = [](std::string_view text, std::string_view host, std::optional<std::uint16_t> port) {
            auto const found = hostAndPort(text);
            return found && found->host == host && found->port == port;
        };
    CHECK(reads("192.0.2.7", "192.0.2.7", std::nullopt), "a host alone");
    CHECK(reads("probe.local:4100", "probe.local", 4100), "a name and a port");
    CHECK(reads("2001:db8::7", "2001:db8::7", std::nullopt), "an IPv6 address: whole");
    CHECK(reads("::1", "::1", std::nullopt), "the IPv6 loopback: whole");
    CHECK(reads("[::1]", "::1", std::nullopt), "in brackets, no port");
    CHECK(reads("[2001:db8::7]:15373", "2001:db8::7", 15373), "in brackets with a port");
    CHECK(reads("192.0.2.7:65535", "192.0.2.7", 65535), "the last port");
    CHECK(reads("fe80::1%eth0", "fe80::1%eth0", std::nullopt),
          "a link-local address with its zone: whole");
    CHECK(reads("[fe80::1%eth0]:4100", "fe80::1%eth0", 4100), "with its zone in brackets, a port");
    CHECK(reads("::ffff:192.0.2.7", "::ffff:192.0.2.7", std::nullopt),
          "an IPv4-mapped address: whole");
    for(char const* const bad : {"",
                                 ":4100",
                                 "192.0.2.7:",
                                 "192.0.2.7:0",
                                 "192.0.2.7:65536",
                                 "192.0.2.7:x",
                                 "192.0.2.7:+1",
                                 "[]",
                                 "[]:4100",
                                 "[::1",
                                 "[::1]4100",
                                 "[::1]:",
                                 "[::1]:0",
                                 "[::1]:99999",
                                 "192.0.2.7:4100:",
                                 "probe.local::",
                                 "probe.local:4100:7",
                                 "fe80::1%",
                                 "[probe.local]:4100",
                                 "[192.0.2.7]"})
    {
        CHECKF(!hostAndPort(bad), "refused: \"%s\"", bad);
    }
}

void profileSum() {
    using uc_log::printer::Profile;
    using Counts = std::map<std::uint32_t, std::uint64_t>;
    // a block of counts with one address in it
    auto const counts
      = [](std::uint32_t run, std::uint8_t core, std::uint32_t pc, std::uint32_t count) {
            W::ProfileCounts block{.run = run, .core = core, .counts = {}};
            block.counts.push_back(PcCount{.pc = pc, .count = count});
            return W::Block{.at = {}, .position = {}, .body = block};
        };
    auto const ended = [](std::uint32_t run, std::initializer_list<ProfileTotals> cores) {
        W::ProfileEnded block{.run    = run,
                              .why    = ProfileEnd::timeUp,
                              .lasted = ProbeTime{5000},
                              .cores  = {}};
        for(auto const& core : cores) { block.cores.push_back(core); }
        return W::Block{.at = {}, .position = {}, .body = block};
    };
    auto const totals = [](std::uint8_t  core,
                           std::uint64_t samples,
                           std::uint64_t none,
                           std::uint32_t uncounted = 0,
                           std::uint32_t failed    = 0) {
        return ProfileTotals{.core      = core,
                             .samples   = samples,
                             .none      = none,
                             .uncounted = uncounted,
                             .failed    = failed};
    };

    ProfileSum sum;
    sum.take(counts(7, 0, 0x1000'0100, 3));
    CHECK(!sum.running() && sum.taken().state == Profile::State::none,
          "no run begun: nothing is summed");

    sum.begin(7);
    sum.take(counts(7, 1, 0x1000'0300, 2));
    sum.take(counts(7, 0, 0x1000'0100, 3));
    sum.take(counts(6, 0, 0x1000'0100, 50));
    sum.take(ended(6, {totals(0, 50, 0)}));
    auto const meanwhile = sum.taken();
    CHECK(sum.running() && meanwhile.state == Profile::State::running && meanwhile.byItself
            && meanwhile.cores.empty(),
          "the end of another run is not this one's; a run that goes on hands out nothing yet");
    sum.take(counts(7, 0, 0x1000'0101, 1));
    sum.take(ended(7, {totals(0, 5, 1, 0, 3), totals(1, 2, 0)}));
    sum.take(counts(7, 0, 0x1000'0100, 9));
    CHECK(!sum.running(), "ended with its own end");
    auto const profile = sum.taken();
    CHECK(profile.state == Profile::State::ended && profile.byItself && profile.lasted == 5ms
            && profile.cores.size() == 2 && profile.cores[0].core == 0
            && profile.cores[1].core == 1,
          "the lowest core first, whichever told first");
    if(profile.cores.size() == 2) {
        Counts const core0{
          {0x1000'0100, 4}
        };
        Counts const core1{
          {0x1000'0300, 2}
        };
        CHECK(
          profile.cores[0].counts == core0 && profile.cores[0].samples == 5
            && profile.cores[0].none == 1 && profile.cores[0].uncounted == 0
            && profile.cores[1].counts == core1 && profile.cores[1].samples == 2,
          "the run's own blocks up to its end: another run's, and one behind the end, left out");
        CHECK(profile.cores[0].failed == 3 && profile.cores[1].failed == 0,
              "the bursts the target did not answer, as the end tells them");
    }
    CHECK(sum.taken().state == Profile::State::none, "handed out once");

    sum.begin(8);
    sum.take(counts(8, 0, 0x1000'0100, 3));
    sum.begin(9);
    sum.take(ended(9, {totals(1, 0, 0)}));
    auto const next = sum.taken();
    CHECK(next.state == Profile::State::ended && next.cores.size() == 1 && next.cores[0].core == 1
            && next.cores[0].counts.empty(),
          "a run begun over one not handed out: what that one summed is dropped");

    sum.begin(10);
    sum.take(counts(10, 0, 0x1000'0100, 3));
    sum.drop();
    sum.take(ended(10, {totals(0, 3, 0)}));
    CHECK(!sum.running() && sum.taken().state == Profile::State::none,
          "a run dropped: nothing more of it is summed, nothing handed out");

    // more addresses than a core's counts hold: the ones behind are samples in no count, like the probe's own
    sum.begin(11);
    constexpr std::uint32_t most = uc_log::printer::profileAddressesMost;
    for(std::uint32_t at = 0; at != most;) {
        W::ProfileCounts block{.run = 11, .core = 0, .counts = {}};
        for(; at != most && block.counts.size() != Limit::profileCounts; ++at) {
            block.counts.push_back(PcCount{.pc = 0x1000'0000U + (2U * at), .count = 1});
        }
        sum.take(W::Block{.at = {}, .position = {}, .body = block});
    }
    sum.take(counts(11, 0, 0x1000'0000U + (2U * most), 3));
    sum.take(counts(11, 0, 0x1000'0000, 5));
    sum.take(counts(11, 0, 0x0FFF'FFF0, 4));
    sum.take(ended(11, {totals(0, most + 14, 0, 2)}));
    auto const full = sum.taken();
    CHECK(full.state == Profile::State::ended && full.cores.size() == 1
            && full.cores[0].counts.size() == most,
          "very many addresses: a core's counts hold their most, no more");
    if(full.cores.size() == 1) {
        auto const& core = full.cores[0];
        CHECK(
          core.counts.at(0x1000'0000) == 6 && !core.counts.contains(0x0FFF'FFF0)
            && core.uncounted == 9 && core.counted() == most + 5
            && core.samples == core.none + core.uncounted + core.counted(),
          "an address already there still counts; a new one's samples are in no count, with the "
          "probe's own");
    }
}

// what the probe says it sampled on `core`, as the printer adds it up: the Thumb bit is no address of its own
std::map<std::uint32_t,
         std::uint64_t>
toldBy(FakeProbe const& probe,
       std::uint8_t     core) {
    std::map<std::uint32_t, std::uint64_t> counts;
    for(auto const& [where, count] : probe.profiled) {
        if(where.first == core) { counts[where.second & ~std::uint32_t{1}] += count; }
    }
    return counts;
}

// The core's program counter from now on: `addresses` of them, each sampled once within the first millisecond of a
// profile - 120 to a block of counts, more blocks than one look at the stream takes.
void manyAddresses(FakeProbe&    probe,
                   std::uint8_t  core,
                   std::uint32_t addresses) {
    probe.profiled.clear();
    probe.pcs[core].clear();
    for(std::uint32_t i = 0; i != addresses; ++i) {
        probe.pcs[core].push_back(0x1000'0000U + (2U * i));
    }
    probe.samplesPerMilli = addresses;
}

void transportProfiles() {
    using uc_log::printer::Profile;
    {
        Bench onCore1;
        auto  t1 = onCore1.transport("RP2350_M33_1");
        t1.profileStart(0, 1ms);
        CHECK(onCore1.probe.lastProfileStart.cores == 0b10,
              "no core named, on a transport attached to core 1: core 1");
    }
    Bench bench;
    auto& probe  = bench.probe;
    probe.pcs[0] = {0x1000'0100, 0x1000'0101, 0x1000'0200, uc_log::printer::profileNoAddress};
    probe.pcs[1] = {0x1000'0300};
    auto t       = bench.connect();
    CHECK(t->profilePoll().state == Profile::State::none, "no profile: none to look at");
    t->profileStop();
    CHECK(probe.profileStops == 0, "and none to stop");

    t->profileStart(0, 20ms);
    CHECK(probe.profileStarts == 1 && probe.lastProfileStart.cores == 1
            && probe.lastProfileStart.mode == ProfileMode::counts
            && probe.lastProfileStart.duration == Millis{20},
          "no core named: the one the transport is attached to, counted, for the time asked");
    auto profile = t->profilePoll();
    CHECK(profile.state == Profile::State::running && profile.byItself && profile.cores.empty(),
          "it runs, by itself");
    int polls{};
    while(profile.state == Profile::State::running && polls != 100) {
        Clock::sleep_for(1ms);
        profile = t->profilePoll();
        ++polls;
    }
    // 20 ms at 100 samples a millisecond; every fourth without an address
    CHECK(profile.state == Profile::State::ended && profile.byItself && profile.lasted == 20ms
            && polls == 20 && profile.cores.size() == 1,
          "ended when its time is over");
    CHECK(profile.cores[0].core == 0 && profile.cores[0].samples == 2000
            && profile.cores[0].none == 500 && profile.cores[0].uncounted == 0
            && profile.cores[0].failed == 0 && profile.cores[0].counted() == 1500,
          "the totals the probe ends with");
    CHECK((profile.cores[0].counts
           == std::map<std::uint32_t, std::uint64_t>{
             {0x1000'0100, 1000},
             {0x1000'0200,  500}
    }),
          "every block's counts added up, an address with and without its Thumb bit as one");
    CHECK(t->profilePoll().state == Profile::State::none && !probe.profiling(), "handed out once");

    probe.profiled.clear();
    t->profileStart(0b11, 1000ms);
    CHECK(probe.lastProfileStart.cores == 0b11, "the cores named");
    Clock::sleep_for(5ms);
    CHECK(t->profilePoll().state == Profile::State::running, "both cores, and time left");
    t->profileStop();
    CHECK(probe.profileStops == 1, "stopped");
    profile = t->profilePoll();
    CHECK(profile.state == Profile::State::ended && profile.lasted == 5ms
            && profile.cores.size() == 2 && profile.cores[0].core == 0
            && profile.cores[1].core == 1,
          "a stopped profile: what it had, the lowest core first");
    CHECK(profile.cores[0].samples == 500 && profile.cores[1].samples == 500
            && profile.cores[1].none == 0 && profile.cores[0].counts == toldBy(probe, 0)
            && profile.cores[1].counts == toldBy(probe, 1)
            && profile.cores[1].counts.at(0x1000'0300) == 500,
          "each core's own counts");

    // one at a time: a start over a profile somebody still looks at leaves it alone
    t->profileStart(1, 10s);
    Clock::sleep_for(1900ms);
    CHECK(t->profilePoll().state == Profile::State::running, "a profile that is looked at");
    Clock::sleep_for(1900ms);
    CHECK(throws<std::runtime_error>([&] { t->profileStart(1, 10ms); }) && probe.profileStops == 1
            && probe.profileStarts == 3 && probe.profiling(),
          "a start over it: refused, the profile runs on");
    CHECK(t->profilePoll().state == Profile::State::running, "and is still its asker's");
    // a profile nobody has looked at for two seconds (whoever asked gave up): the next start ends it - and is
    // refused once more for as long as the probe has not told that one's end
    probe.profileEndHeld = true;
    Clock::sleep_for(2000ms);
    std::string refusedAs;
    try {
        t->profileStart(1, 10ms);
    } catch(Refused const&) {
        refusedAs = "the probe's own refusal";
    } catch(std::runtime_error const& e) { refusedAs = e.what(); }
    CHECK(refusedAs.contains("ask again") && probe.profileStops == 2 && probe.profileStarts == 3,
          "a start over a profile left behind: that one is stopped, the start to be asked again");
    CHECK(t->profilePoll().state == Profile::State::none, "what it sampled is nobody's any more");
    probe.profileEndHeld = false;
    t->profileStart(1, 10ms);
    CHECK(probe.profileStarts == 4 && probe.profileStops == 2,
          "and the start asked again is taken, the old one's last blocks left out of it");

    auto other = bench.connect();
    CHECK(throws<Refused>([&] { other->profileStart(2, 10ms); }) && probe.profileStarts == 4,
          "one profile a probe: another client's start is refused while it runs");
    CHECK(other->profilePoll().state == Profile::State::none, "and that client has none");
    Clock::sleep_for(10ms);
    CHECK(t->profilePoll().state == Profile::State::ended, "the first client's goes on to its end");
    other->profileStart(2, 2ms);
    Clock::sleep_for(2ms);
    profile = other->profilePoll();
    CHECK(profile.state == Profile::State::ended && profile.cores.size() == 1
            && profile.cores[0].core == 1 && profile.cores[0].samples == 200,
          "then the other's, of the core it named");
    other->profileStart(2, 2ms);
    Clock::sleep_for(2ms);
    auto const startsBefore = probe.profileStarts;
    other->profileStart(2, 3ms);
    CHECK(probe.profileStarts == startsBefore + 1,
          "a start over a profile that is over, its end not looked at: taken - the stream is read "
          "first");
    Clock::sleep_for(3ms);
    profile = other->profilePoll();
    CHECK(profile.state == Profile::State::ended && profile.lasted == 3ms
            && profile.cores.size() == 1 && profile.cores[0].samples == 300,
          "and is the one that is looked at, nothing of the one before in it");

    // a probe that tells more of a profile than one look takes (very many addresses): the look ends all the same
    manyAddresses(probe, 0, 130'000);   // 1084 blocks of counts, and the end
    t->profileStart(1, 1ms);
    Clock::sleep_for(1ms);
    CHECK(t->profilePoll().state == Profile::State::running,
          "a look takes a bounded number of the stream's blocks");
    profile = t->profilePoll();
    CHECK(profile.state == Profile::State::ended && profile.cores.size() == 1
            && profile.cores[0].samples == 130'000 && profile.cores[0].counts == toldBy(probe, 0),
          "the next look takes the rest");

    // a profile ends with its connection
    t->profileStart(1, 1000ms);
    t.reset();
    CHECK(!probe.profiling(), "the client gone: the probe's profile with it");
}

void transportProfilesBesideTheLog() {
    using uc_log::printer::Profile;
    PumpBench b;
    auto&     probe = b.bench.probe;
    probe.pcs[0]    = {0x1000'0100, 0x1000'0200};
    CHECK(b.open(), "a source");
    CHECK(b.log(300), "a log");
    b.transport->profileStart(0, 10ms);
    std::size_t logged{300};
    std::size_t read{};
    Profile     profile{};
    bool        inOrder{true};
    for(int pass = 0; pass != 15; ++pass) {
        // the source is the stream's reader: its passes take the profile's blocks with the log's
        auto const passed = b.source->readPass(b.outs());
        inOrder           = inOrder && b.got(passed[0], passed[0].size());
        read += passed[0].size();
        if(auto polled = b.transport->profilePoll(); polled.state != Profile::State::running) {
            if(polled.state == Profile::State::ended) { profile = std::move(polled); }
        }
        if(pass == 3 || pass == 7) {
            CHECK(b.log(200), "more of the log under the profile");
            logged += 200;
        }
        Clock::sleep_for(1ms);
    }
    CHECK(inOrder && read == logged && logged == 700,
          "the log beside a profile: every byte, once, in order");
    CHECK(profile.state == Profile::State::ended && profile.lasted == 10ms
            && profile.cores.size() == 1 && profile.cores[0].samples == 1000
            && profile.cores[0].counts == toldBy(probe, 0)
            && profile.cores[0].counts.at(0x1000'0100) == 500,
          "the profile beside the log: all of it, taken by the source's passes");

    // a probe that tells more of a profile than one pass takes (very many addresses): the pass ends all the same
    constexpr std::uint32_t addresses = 130'000;   // 1084 blocks of counts, and the end
    manyAddresses(probe, 0, addresses);
    b.transport->profileStart(0, 1ms);
    Clock::sleep_for(1ms);
    static_cast<void>(b.source->readPass(b.outs()));
    CHECK(b.transport->profilePoll().state == Profile::State::running,
          "a pass takes a bounded number of the blocks that bring no log");
    static_cast<void>(b.source->readPass(b.outs()));
    profile = b.transport->profilePoll();
    CHECK(profile.state == Profile::State::ended && profile.cores.size() == 1
            && profile.cores[0].samples == addresses && profile.cores[0].counts.size() == addresses
            && profile.cores[0].counts == toldBy(probe, 0),
          "the next pass takes the rest");

    // the bound is on those blocks alone: the log's own end a pass by their bytes
    constexpr std::size_t bytes
      = 1100;   // each a block of its own, more than a pass takes of the others
    std::array<std::byte, 4> word{};
    bool                     loggedAll{true};
    for(std::size_t i = 0; i != bytes; ++i) {
        loggedAll = loggedAll && b.log(1);
        b.transport->readMemory(ram,
                                word);   // (a request: the probe works, its pump tells the byte)
    }
    auto const all = b.source->readPass(b.outs());
    CHECK(loggedAll && b.got(all[0], bytes),
          "very many small blocks of the log: one pass takes them all");
    CHECK(b.errors.empty(), "nothing to report");
}

// ---- flashing
constexpr std::uint32_t flashAt     = 0x1000'0000;
constexpr std::uint32_t flashBytes  = 0x1'0000;   // sixteen sectors
constexpr std::uint32_t sectorBytes = 0x1000;

// `count` sectors' bytes, as a size
constexpr std::size_t sectors(std::size_t count) { return count * sectorBytes; }

using uc_log::test::countingBytes;
using uc_log::test::HexFile;
using uc_log::test::HexPiece;

// `n` bytes of the fake's flash at `address`
std::span<std::byte const> flashOf(FakeProbe const& probe,
                                   std::uint32_t    address,
                                   std::size_t      n) {
    return std::span<std::byte const>{probe.regions.at(flashAt)}.subspan(address - flashAt, n);
}

bool erased(std::span<std::byte const> bytes) {
    return std::ranges::all_of(bytes, [](std::byte b) { return b == std::byte{0xFF}; });
}

bool same(std::span<std::byte const> a,
          std::span<std::byte const> b) {
    return std::ranges::equal(a, b);
}

// What `f` was refused with; nullopt: it was not refused.
template<typename F>
std::optional<Failure> refusedWith(F&& f) {
    try {
        std::forward<F>(f)();
    } catch(Refused const& e) { return e.why; }
    return std::nullopt;
}

// The text of the runtime_error `f` threw; empty: none.
template<typename F>
std::string failure(F&& f) {
    try {
        std::forward<F>(f)();
    } catch(std::runtime_error const& e) { return e.what(); }
    return {};
}

bool saidAny(std::vector<std::string> const& said,
             std::string_view                needle) {
    return std::ranges::any_of(said, [&](auto const& m) { return m.contains(needle); });
}

void transportFlash() {
    Bench bench;
    bench.probe.addFlash(flashAt, flashBytes, sectorBytes);
    bench.probe.setWord(flashAt + sectorBytes,
                        0x1234'5678);   // in a sector the image does not touch
    auto t = bench.transport();
    // 16 bytes at 0x10, and - behind a gap of a whole sector - 32 bytes across the boundary of sectors 2 and 3
    HexFile const image{
      "probe_flash_gap",
      {HexPiece{.address = flashAt + 0x10, .data = countingBytes(16, 1)},
        HexPiece{.address = flashAt + 0x2FF0, .data = countingBytes(32, 0x40)}}
    };
    t.flash(image.path());
    auto const& sent = bench.probe.flashWrites;
    CHECK(sent.size() == 3 && sent[0].address == flashAt + 0x2000
            && sent[1].address == flashAt + 0x3000 && sent[2].address == flashAt,
          "the three sectors the image touches, not the one in the gap: the first one last");
    CHECK(std::ranges::all_of(
            sent,
            [](auto const& d) {
                return d.data.size() == sectorBytes
                    && d.crc == uc_log::printer::crc32(std::span<std::byte const>{d.data});
            }),
          "each one whole, with its CRC-32");
    if(sent.size() == 3) {
        auto const first = std::span<std::byte const>{sent[2].data};
        CHECK(erased(first.first(0x10)) && same(first.subspan(0x10, 16), countingBytes(16, 1))
                && erased(first.subspan(0x20)),
              "the image's bytes in their place, 0xFF around them");
        auto const end   = std::span<std::byte const>{sent[0].data};
        auto const begin = std::span<std::byte const>{sent[1].data};
        CHECK(erased(end.first(0xFF0)) && same(end.subspan(0xFF0), countingBytes(16, 0x40)),
              "a piece across two sectors: its first half at the end of the one");
        CHECK(same(begin.first(16), countingBytes(16, 0x50)) && erased(begin.subspan(16)),
              "its second half at the beginning of the other");
    }
    CHECK(bench.probe.word(flashAt + sectorBytes) == 0x1234'5678
            && erased(flashOf(bench.probe, flashAt + sectorBytes + 4, sectorBytes - 4)),
          "the sector in the gap keeps what it held");
    CHECK(same(flashOf(bench.probe, flashAt + 0x10, 16), countingBytes(16, 1))
            && same(flashOf(bench.probe, flashAt + 0x2FF0, 32), countingBytes(32, 0x40)),
          "the flash holds the image");
    CHECK(bench.probe.flashPlans.size() == 1 && bench.probe.flashPlans[0].present == 0b1101
            && bench.probe.flashPlans[0].crcs.size() == 3,
          "one unit planned: its three sectors and their CRCs");
    CHECK(bench.probe.flashProgramOrder.size() == 3
            && bench.probe.flashProgramOrder.back() == flashAt,
          "the first sector programmed last");
    auto const& verifies = bench.probe.flashVerifies;
    CHECK(
      verifies.size() == 2 && verifies[0].present == 0b1100 && verifies[1].present == 0b0001
        && verifies[0].sha256
             == sha256Of(
               std::span<std::byte const>{bench.probe.regions.at(flashAt)}.subspan(0x2000, 0x2000)),
      "the unit verified without its first sector, by the SHA-256 of what it should hold; the "
      "first sector alone, "
      "last");
    CHECK(bench.probe.flashBegins == 1 && bench.probe.flashEnds == 1
            && bench.probe.flashProgrammed == 3 && !bench.probe.flashing(),
          "one flashing, begun and ended, three sectors programmed");
    CHECK(bench.probe.lastFlashEnded && !bench.probe.lastFlashEnded->fault
            && bench.probe.lastFlashEnd && bench.probe.lastFlashEnd->halt,
          "ended without a fault, the core halted at its vector by the FlashEnd");
    CHECK(bench.probe.lastReset.haltAtVector && bench.probe.lastReset.kind == ResetKind::system
            && bench.probe.halted,
          "then the target reset and halted at its reset vector: a Reset comes next (FlashEnd)");
    CHECK(
      !bench.said.empty()
        && bench.said.back().starts_with("flashed " + image.path() + ": 3 of 3 sectors programmed")
        && bench.said.back().contains("SHA-256 of every unit computed by the target")
        && bench.said.back().contains("read mode EBh"),
      "said in one line, with the probe's counts");

    // the same image again: every sector holds it already
    t.flash(image.path());
    CHECK(sent.size() == 3 && bench.probe.flashProgrammed == 3,
          "no sector is sent, none programmed");
    CHECK(bench.probe.flashVerifies.size() == 4, "and both verified again");
    CHECK(bench.said.back().contains(": 0 of 3 sectors programmed"), "said so");
}

void flashedLineTimes() {
    using std::chrono::microseconds;
    uc_log::probe::FlashOutcome outcome{};
    outcome.ended = HostWire::FlashEnded{
      .times = {.open     = microseconds{31'900},
                .plan     = microseconds{8'100},
                .erase    = microseconds{900'000},
                .program  = microseconds{640'000},
                .verify   = microseconds{47'000},
                .chipIdle = microseconds{5'000}}
    };
    auto const line = uc_log::probe::flashedLine("a.hex", outcome, std::chrono::milliseconds{1640});
    CHECK(line.ends_with("; in 1640 ms (open 31, plan "
                         "8, erase 900, program 640, verify 47, chip idle 5)"),
          "where the time went, the target made ready first");
}

void hostSha256() {
    std::string_view const abc{"abc"};
    auto const             sum = sha256Of(std::as_bytes(std::span{abc}));
    // FIPS 180-4's example (NIST CSRC, SHA256.pdf): ba7816bf 8f01cfea 414140de 5dae2223 b00361a3 96177a9c b410ff61
    // f20015ad
    CHECK(sum[0] == 0xBA && sum[1] == 0x78 && sum[30] == 0x15 && sum[31] == 0xAD,
          "SHA-256 of \"abc\"");
}

constexpr std::uint32_t unitBytes = 0x1'0000;
constexpr std::uint32_t bigFlash  = 0x10'0000;   // sixteen units

// An image of `units` whole units from the flash's beginning.
HexFile wholeUnits(std::string_view name,
                   unsigned         units,
                   std::uint8_t     from) {
    return HexFile{
      name,
      {HexPiece{.address = flashAt, .data = countingBytes(units * std::size_t{unitBytes}, from)}}};
}

void flashPlansFirst() {
    Bench bench;
    bench.probe.addFlash(flashAt, bigFlash, sectorBytes);
    auto t = bench.transport();
    // two sectors in each of four units
    auto const piece = [](std::uint32_t unit) {
        return HexPiece{.address = flashAt + unit * unitBytes + 0x3000,
                        .data    = countingBytes(sectors(2), static_cast<std::uint8_t>(unit))};
    };
    HexFile const image{
      "probe_flash_plans",
      {HexPiece{.address = flashAt, .data = countingBytes(16, 9)},
        piece(0),
        piece(1),
        piece(2),
        piece(3)}
    };
    t.flash(image.path());
    auto const& asked = bench.probe.flashAsked;
    using Ask         = FakeProbe::FlashAsk;
    auto const firstData
      = std::ranges::find_if(asked, [](auto const& a) { return a.what == Ask::data; })
      - asked.begin();
    auto const plansBefore
      = std::ranges::count_if(asked.begin(), asked.begin() + firstData, [](auto const& a) {
            return a.what == Ask::plan;
        });
    CHECK(plansBefore == 4 && bench.probe.flashPlans.size() == 4,
          "every unit planned before the first FlashData");
    CHECK(asked.size() > 4 && asked[4].unread == 3,
          "the plans sent one behind the other, none waiting for an answer");
    CHECK(bench.probe.flashWrites.size() == 9 && bench.probe.flashWrites.back().address == flashAt,
          "the eight sectors, then the first one");
    CHECK(same(flashOf(bench.probe, flashAt + 3 * unitBytes + 0x3000, sectors(2)),
               countingBytes(sectors(2), 3)),
          "written");
}

void flashAheadBySlots() {
    for(std::uint8_t const slots : {std::uint8_t{1}, std::uint8_t{2}, std::uint8_t{4}}) {
        Bench bench;
        bench.probe.addFlash(flashAt, bigFlash, sectorBytes);
        bench.probe.flashSlots = slots;
        auto          t        = bench.transport();
        HexFile const image    = wholeUnits("probe_flash_slots", 8, slots);
        auto const    before   = Clock::now();
        t.flash(image.path());
        CHECK(same(flashOf(bench.probe, flashAt, 8 * std::size_t{unitBytes}),
                   countingBytes(8 * std::size_t{unitBytes}, slots)),
              "eight whole units written");
        CHECK(bench.probe.flashNoStage == 0, "no FlashData came for a unit beyond the stages");
        CHECK(bench.probe.flashStagesMost == slots, "every stage the probe has, used");
        CHECK(bench.probe.flashAheadMost >= std::size_t{slots} * 16 - 2,
              "the sectors of all of them sent without waiting for an answer");
        CHECK(bench.probe.lastFlashEnded && bench.probe.lastFlashEnded->erasedBlocks == 8,
              "each unit erased as a block");
        // the fake's chip: 150 ms a D8h, 6.4 ms a sector's pages - the host keeps it busy from the first erase on
        // (2021 ms measured by the virtual clock, against the chip's 2019 ms)
        CHECK(Clock::now() - before < 8 * (150ms + 16 * 6400us) + 10ms, "in the chip's time");
    }
}

// A reset by the line ended the flashing in the middle (Service.hpp endFlashingForLine): the next request is refused as
// one without a FlashBegin, and so is the FlashEnd - said so, not taken for a sector outside the flash.
void flashEndedByLine() {
    Bench bench;
    bench.probe.addFlash(flashAt, bigFlash, sectorBytes);
    auto          t = bench.transport();
    HexFile const two{
      "probe_flash_line",
      {HexPiece{.address = flashAt, .data = countingBytes(3 * std::size_t{sectorBytes}, 0x30)}}};
    bench.probe.lineEndsFlashingAt = flashAt + sectorBytes;
    auto const resets              = bench.probe.resets;
    auto const errors              = bench.errors.size();
    auto const what                = failure([&] { t.flash(two.path()); });
    CHECK(what.contains("the sector at 0x10001000") && what.contains("a reset by the line")
            && !what.contains("outside the target's flash"),
          "a flashing the line ended: said so");
    CHECK(!bench.probe.flashing() && bench.probe.resets == resets + 1 && !bench.probe.halted,
          "the line's reset lets the target run; nothing more is asked of it");
    CHECK(std::ranges::none_of(
            std::span{bench.errors}.subspan(errors),
            [](std::string const& e) { return e.contains("after a failed flashing"); }),
          "no FlashEnd refused behind it said as an error of its own");
    bench.probe.lineEndsFlashingAt.reset();
    t.flash(two.path());
    CHECK(same(flashOf(bench.probe, flashAt, 3 * std::size_t{sectorBytes}),
               countingBytes(3 * std::size_t{sectorBytes}, 0x30)),
          "the next flashing writes the image");
}

// Units that want nothing between units that do (one stage): no unit counted in flight for them, so no FlashSync more
// than for the units written.
void flashSkipsUnchangedUnits() {
    Bench bench;
    bench.probe.addFlash(flashAt, bigFlash, sectorBytes);
    bench.probe.flashSlots = 1;
    auto t                 = bench.transport();
    t.flash(wholeUnits("probe_flash_skip_before", 8, 3).path());
    auto const piece = [](std::uint32_t u) {
        return HexPiece{.address = flashAt + u * unitBytes,
                        .data    = countingBytes(unitBytes, (u % 2) != 0 ? 9 : 3)};
    };
    HexFile const image{
      "probe_flash_skip",
      {piece(0), piece(1), piece(2), piece(3), piece(4), piece(5), piece(6), piece(7)}
    };
    auto const syncs  = bench.probe.flashSyncs;
    auto const before = Clock::now();
    t.flash(image.path());
    // 1062 ms and 19 FlashSyncs measured by the virtual clock: four units at the chip's time and the first sector
    CHECK(Clock::now() - before < 1070ms, "in the chip's time");
    CHECK(bench.probe.flashSyncs - syncs <= 19, "no FlashSync for a unit that wants nothing");
    CHECK(same(flashOf(bench.probe, flashAt + unitBytes, unitBytes), countingBytes(unitBytes, 9)),
          "written");
}

// A unit whose one sector arrives corrupt keeps its stage: the next FlashSync still counts it pending, so the host
// does not count it done and send one unit's sectors more than the probe has stages for (Flasher::data). Three stages,
// two whole units in front, the one-sector unit's sector corrupt once, three whole units behind.
void flashCorruptSoleSector() {
    Bench bench;
    bench.probe.addFlash(flashAt, bigFlash, sectorBytes);
    bench.probe.flashSlots = 3;
    auto          t        = bench.transport();
    HexFile const image{
      "probe_flash_corrupt_sole",
      {HexPiece{.address = flashAt, .data = countingBytes(2 * std::size_t{unitBytes}, 3)},
        HexPiece{.address = flashAt + 2 * unitBytes, .data = countingBytes(sectors(1), 5)},
        HexPiece{.address = flashAt + 3 * unitBytes,
                .data    = countingBytes(3 * std::size_t{unitBytes}, 7)}}
    };
    bench.probe.flashRefusals.push_back(FakeProbe::FlashRefusal{.sector = flashAt + 2 * unitBytes,
                                                                .stage  = FlashStage::staged,
                                                                .times  = 1});
    auto const what = failure([&] { t.flash(image.path()); });
    CHECKF(what.empty(),
           "a sector sent again once (corrupt) does not fail the flashing: %s",
           what.c_str());
    CHECK(bench.probe.flashNoStage == 0U, "no FlashData came for a unit beyond the stages");
    CHECK(bench.probe.flashCorrupts == 1U, "the sector came corrupt once");
}

void flashCorruptOnce() {
    Bench bench;
    bench.probe.addFlash(flashAt, bigFlash, sectorBytes);
    auto          t     = bench.transport();
    HexFile const image = wholeUnits("probe_flash_corrupt", 2, 1);
    bench.probe.flashRefusals.push_back(
      FakeProbe::FlashRefusal{.sector = flashAt + unitBytes + 0x5000,
                              .stage  = FlashStage::staged,
                              .times  = 1});
    t.flash(image.path());
    CHECK(bench.probe.flashCorrupts == 1
            && std::ranges::count_if(
                 bench.probe.flashWrites,
                 [](auto const& d) { return d.address == flashAt + unitBytes + 0x5000; })
                 == 2,
          "a sector the probe got corrupt: sent once more");
    CHECK(same(flashOf(bench.probe, flashAt, 2 * std::size_t{unitBytes}),
               countingBytes(2 * std::size_t{unitBytes}, 1)),
          "and the image written");
    CHECK(bench.said.back().contains("1 sector sent again"), "said");

    HexFile const other = wholeUnits("probe_flash_corrupt_twice", 2, 7);
    bench.probe.flashRefusals.push_back(
      FakeProbe::FlashRefusal{.sector = flashAt + unitBytes + 0x5000,
                              .stage  = FlashStage::staged,
                              .times  = 2});
    auto const ends = bench.probe.flashEnds;
    auto const what = failure([&] { t.flash(other.path()); });
    CHECK(what.contains("the sector at 0x10015000 did not arrive whole in the target's RAM, twice"),
          "corrupt again: the flashing fails");
    CHECK(bench.probe.flashCorrupts == 3
            && std::ranges::count_if(
                 bench.probe.flashWrites,
                 [](auto const& d) { return d.address == flashAt + unitBytes + 0x5000; })
                 == 4,
          "not sent a third time");
    CHECK(bench.probe.flashEnds == ends + 1 && !bench.probe.flashing() && !bench.probe.halted
            && bench.probe.lastFlashEnd && !bench.probe.lastFlashEnd->halt,
          "the flashing ended behind it, the target let run");
}

void flashUnitAgain() {
    Bench bench;
    bench.probe.addFlash(flashAt, bigFlash, sectorBytes);
    auto          t     = bench.transport();
    HexFile const image = wholeUnits("probe_flash_again", 3, 2);
    // a sector programmed wrong once: its unit's FlashVerify refused, the unit planned, sent and verified again
    bench.probe.flashRefusals.push_back(
      FakeProbe::FlashRefusal{.sector = flashAt + unitBytes + 0x2000,
                              .stage  = FlashStage::program,
                              .times  = 1});
    t.flash(image.path());
    CHECK(same(flashOf(bench.probe, flashAt, 3 * std::size_t{unitBytes}),
               countingBytes(3 * std::size_t{unitBytes}, 2)),
          "a unit the flash did not hold: written again, and the image is there");
    CHECK(bench.probe.flashPlans.size() == 4
            && bench.probe.flashPlans.back().address == flashAt + unitBytes
            && bench.probe.lastFlashEnded.value_or(W::FlashEnded{}).retries == 1,
          "planned again, that unit alone");
    CHECK(bench.said.back().contains("1 unit written again"), "said");
    CHECK(bench.probe.flashProgramOrder.back() == flashAt, "the first sector still last");

    HexFile const other = wholeUnits("probe_flash_again_twice", 3, 4);
    bench.probe.flashRefusals.push_back(
      FakeProbe::FlashRefusal{.sector = flashAt + unitBytes + 0x2000,
                              .stage  = FlashStage::verify,
                              .times  = 2});
    t.flash(other.path());
    CHECK(bench.probe.lastFlashEnded.value_or(W::FlashEnded{}).retries == 2
            && bench.said.back().contains("2 units written again"),
          "refused twice: written twice again, then verified");

    HexFile const third  = wholeUnits("probe_flash_again_thrice", 3, 6);
    auto const    plans  = bench.probe.flashPlans.size();
    auto const    writes = bench.probe.flashProgramOrder.size();
    bench.probe.flashRefusals.push_back(
      FakeProbe::FlashRefusal{.sector = flashAt + unitBytes + 0x2000,
                              .stage  = FlashStage::verify,
                              .times  = 3});
    auto const what = failure([&] { t.flash(third.path()); });
    CHECK(what.contains("the flash does not hold the unit at 0x10010000: written 3 times"),
          "refused a third time: the flashing fails");
    CHECK(bench.probe.flashPlans.size() == plans + 3 + 2, "planned twice again, no more");
    CHECK(
      std::ranges::find(bench.probe.flashProgramOrder.begin() + static_cast<std::ptrdiff_t>(writes),
                        bench.probe.flashProgramOrder.end(),
                        flashAt)
        == bench.probe.flashProgramOrder.end(),
      "and the first sector not programmed");
    CHECK(bench.probe.lastFlashEnded && bench.probe.lastFlashEnded->fault && !bench.probe.flashing()
            && !bench.probe.halted,
          "the flashing ended with its fault, the target let run");
}

// The unit that holds the image's first sector, refused by its FlashVerify: planned again without that sector (its
// client leaves it out), and the sector goes again behind it - erased, sent, programmed and verified last, once.
void flashFirstUnitAgain() {
    Bench bench;
    bench.probe.addFlash(flashAt, bigFlash, sectorBytes);
    auto          t     = bench.transport();
    HexFile const image = wholeUnits("probe_flash_first_again", 2, 5);
    bench.probe.flashRefusals.push_back(FakeProbe::FlashRefusal{.sector = flashAt + 0x3000,
                                                                .stage  = FlashStage::program,
                                                                .times  = 1});
    t.flash(image.path());
    CHECK(same(flashOf(bench.probe, flashAt, 2 * std::size_t{unitBytes}),
               countingBytes(2 * std::size_t{unitBytes}, 5)),
          "the first unit written again, and the image is there");
    CHECK(bench.probe.flashPlans.size() == 3 && bench.probe.flashPlans.back().address == flashAt
            && (bench.probe.flashPlans.back().present & 1U) == 0,
          "planned again, the first sector left out of its present");
    auto const firsts = std::ranges::count_if(bench.probe.flashVerifies, [](auto const& v) {
        return v.address == flashAt && v.present == 1U;
    });
    CHECK(firsts == 1, "the first sector's own FlashVerify asked once, taken at once");
    CHECK(bench.probe.flashProgramOrder.back() == flashAt
            && std::ranges::count(bench.probe.flashProgramOrder, flashAt) == 1,
          "the first sector programmed once, last");
    CHECK(bench.said.back().contains("1 unit written again"), "said");
}

// An unchanged image whose first unit's SHA-256 is refused once (the flash right, the sum read wrong): planned again
// it is written again whole (its CRCs cannot say which sector the sum saw differ), the image's first sector with it -
// the probe erases that sector first (commit order), and it is sent, programmed last and verified once.
void flashFirstUnitAgainUnchanged() {
    Bench bench;
    bench.probe.addFlash(flashAt, bigFlash, sectorBytes);
    auto          t     = bench.transport();
    HexFile const image = wholeUnits("probe_flash_first_again_same", 2, 9);
    t.flash(image.path());
    auto const writes = bench.probe.flashWrites.size();
    bench.probe.flashRefusals.push_back(FakeProbe::FlashRefusal{.sector = flashAt + 0x3000,
                                                                .stage  = FlashStage::verify,
                                                                .times  = 1,
                                                                .why    = Failure::flash});
    auto const verifies = bench.probe.flashVerifies.size();
    t.flash(image.path());
    CHECK(same(flashOf(bench.probe, flashAt, 2 * std::size_t{unitBytes}),
               countingBytes(2 * std::size_t{unitBytes}, 9)),
          "the image there");
    CHECK(bench.probe.flashWrites.size() == writes + 16
            && bench.probe.flashWrites.back().address == flashAt,
          "the unit planned again sent whole, the first sector last");
    auto const firsts = std::ranges::count_if(
      bench.probe.flashVerifies.begin() + static_cast<std::ptrdiff_t>(verifies),
      bench.probe.flashVerifies.end(),
      [](auto const& v) { return v.address == flashAt && v.present == 1U; });
    CHECK(firsts == 1, "its own FlashVerify once, taken at once");
    CHECK(bench.said.back().contains("1 unit written again"), "said");
}

// An image the flash holds but for a sector whose CRC-32 collides with the image's, for good: nothing is written by
// the plan, the unit's SHA-256 differs, the unit is planned again and - its CRCs cannot say which sector differs -
// wants every sector it has, and with them the image's first sector, which the probe erases then (commit order): sent
// before its own FlashVerify, which is taken at once.
void flashCrcCollision() {
    Bench bench;
    bench.probe.addFlash(flashAt, bigFlash, sectorBytes);
    auto          t     = bench.transport();
    HexFile const image = wholeUnits("probe_flash_collision", 2, 8);
    t.flash(image.path());
    auto const writes = bench.probe.flashWrites.size();
    auto const order  = bench.probe.flashProgramOrder.size();
    // a sector of the second unit changed in the flash behind the printer's back, its CRC taken as equal by every
    // plan
    auto const at = flashAt + unitBytes + 0x4000;
    auto       sector
      = std::span{bench.probe.regions.at(flashAt)}.subspan(at - flashAt, std::size_t{sectorBytes});
    sector[7]                    = ~sector[7];
    bench.probe.flashCrcCollides = at;
    t.flash(image.path());
    CHECK(same(flashOf(bench.probe, flashAt, 2 * std::size_t{unitBytes}),
               countingBytes(2 * std::size_t{unitBytes}, 8)),
          "the sector the plan missed written by the unit's second plan");
    CHECK(bench.probe.flashWrites.size() == writes + 17
            && bench.probe.flashWrites[writes].address == flashAt + unitBytes
            && bench.probe.flashWrites[writes + 4].address == at
            && bench.probe.flashWrites.back().address == flashAt,
          "the whole unit, then the first sector: sent before the first sector's own FlashVerify");
    CHECK(bench.probe.flashProgramOrder.size() == order + 17
            && bench.probe.flashProgramOrder.back() == flashAt,
          "all programmed, the first sector last");
    auto const firsts = std::ranges::count_if(bench.probe.flashVerifies, [](auto const& v) {
        return v.address == flashAt && v.present == 1U;
    });
    CHECK(firsts == 2, "the first sector's own FlashVerify once in each flashing: taken at once");
    CHECK(bench.said.back().contains("1 unit written again"), "said");
}

// Every wait on the printer's clock: a chip that stops is given up after the probe's patience without progress, the
// FlashEnd asked again for as long; a probe that stops reading fails a write at its deadline.
void flashPatience() {
    Bench bench;
    bench.probe.addFlash(flashAt, bigFlash, sectorBytes);
    auto          t        = bench.transport();
    HexFile const image    = wholeUnits("probe_flash_patience", 2, 3);
    bench.probe.flashHangs = true;
    auto const before      = Clock::now();
    auto const what        = failure([&] { t.flash(image.path()); });
    auto const took        = Clock::now() - before;
    CHECK(what.contains("the probe's flashing made no progress for 7500 ms"), "given up");
    CHECK(took >= 7500ms && took < 8500ms,
          "after the probe's patience without progress, on the printer's clock");
    CHECK(bench.probe.flashSyncs > 10, "synced all along");
    CHECK(bench.probe.lastFlashEnded && bench.probe.lastFlashEnded->fault
            && bench.probe.lastFlashEnded->fault->stage == FlashStage::busy
            && !bench.probe.flashing(),
          "the FlashEnd behind it: the probe gave the call up itself, with its fault");
    bench.probe.flashHangs = false;
    t.flash(image.path());
    CHECK(same(flashOf(bench.probe, flashAt, 2 * std::size_t{unitBytes}),
               countingBytes(2 * std::size_t{unitBytes}, 3)),
          "the next flashing on the same connection writes it: the probe ended the call itself");
}

void flashWriteDeadline() {
    Bench bench;
    bench.probe.addFlash(flashAt, bigFlash, sectorBytes);
    auto          t           = bench.connect();
    HexFile const image       = wholeUnits("probe_flash_deadline", 2, 5);
    bench.probe.stopReadingAt = flashAt + 0x3000;
    auto const before         = Clock::now();
    CHECK(throws<LinkError>([&] { t->flash(image.path()); }),
          "a probe that takes nothing more: a LinkError");
    auto const took = Clock::now() - before;
    t.reset();   // the connection closed
    CHECK(took >= 7500ms && took < 8s, "at the write's deadline, the probe's patience");
    CHECK(bench.probe.flashAbandoned == 1 && !bench.probe.flashing() && !bench.probe.halted,
          "the probe ended the flashing itself and let the target run");
}

void flashEndWhilePending() {
    Bench bench;
    bench.probe.addFlash(flashAt, bigFlash, sectorBytes);
    auto          t                 = bench.transport();
    HexFile const image             = wholeUnits("probe_flash_pending", 1, 8);
    bench.probe.flashEndPending     = 3;
    bench.probe.flashVerifyBusyMore = 2;
    t.flash(image.path());
    CHECK(bench.probe.flashEndsPending == 3 && bench.probe.flashEnds == 1
            && !bench.probe.flashing(),
          "FlashEnd answered pending: asked again until it ends");
    CHECK(bench.probe.flashVerifyBusy == 2 && bench.probe.lastFlashEnded
            && !bench.probe.lastFlashEnded->fault,
          "a FlashVerify refused busy: synced and asked again");

    // a fault only the FlashEnd tells: the flashing fails
    HexFile const faulted = wholeUnits("probe_flash_end_fault", 1, 11);
    bench.probe.flashEndFault
      = FlashFault{.address = flashAt + 0x4000, .stage = FlashStage::program};
    CHECK(failure([&] {
              t.flash(faulted.path());
          }).contains("the probe ended the flashing with a fault at 0x10004000"),
          "a fault in the FlashEnd: the flashing fails");

    // a probe whose FlashEnd stays pending: given up after its patience, on the printer's clock
    HexFile const other         = wholeUnits("probe_flash_pending_ever", 1, 10);
    bench.probe.flashEndPending = 1'000'000;
    auto const before           = Clock::now();
    CHECK(failure([&] {
              t.flash(other.path());
          }).contains("the probe did not end the flashing within 7500 ms"),
          "a FlashEnd pending for ever: the flashing fails");
    auto const took = Clock::now() - before;
    CHECK(took >= 7500ms && took < 9s, "after the probe's patience");
    CHECK(bench.probe.halted, "and the target halted at its vector as after any flashing");
}

void flashBeginBusy() {
    Bench bench;
    bench.probe.addFlash(flashAt, bigFlash, sectorBytes);
    auto          t            = bench.transport();
    HexFile const image        = wholeUnits("probe_flash_begin_busy", 1, 9);
    bench.probe.flashBeginBusy = 2;
    t.flash(image.path());
    CHECK(bench.probe.flashBegins == 1 && bench.probe.flashBeginBusy == 0
            && same(flashOf(bench.probe, flashAt, unitBytes), countingBytes(unitBytes, 9)),
          "a FlashBegin refused busy: asked again, and the image written");
    CHECK(saidAny(bench.said, "the target's flash part is busy with work it was given before")
            && saidAny(bench.said, "the flash part is ready after 500 ms"),
          "said: that it is the flash part this waits for, and when it was ready");
    CHECK(!saidAny(bench.said, "another of its clients") && !saidAny(bench.said, "this printer's"),
          "and nothing of another client, which there is not");

    // a part that never gets ready
    bench.probe.flashBeginBusy = 1'000'000;
    auto const before          = Clock::now();
    CHECK(failure([&] { t.flash(image.path()); }).contains("the target's flash part stays busy"),
          "a flash part busy for ever: the flashing fails with that cause");
    CHECK(Clock::now() - before >= 120s && Clock::now() - before < 121s, "after two minutes");
    CHECK(bench.errors.empty(), "and nothing of another client among the errors");
    bench.probe.flashBeginBusy = 0;
    // the two causes one behind the other: each is said, and each has its own time
    Client other{bench.probe.control(), "other"};
    other.call(W::Attach{.chip = Chip::rp2350, .core = 0, .speedCap = 1000 * si::kilo<si::hertz>});
    other.call(W::FlashBegin{});
    bench.probe.othersFlashingEndsAfter = 4;
    bench.probe.flashBeginBusy          = 2;
    bench.said.clear();
    t.flash(image.path());
    CHECK(saidAny(bench.said, "keeps the target for another of its clients")
            && saidAny(bench.said, "the target's flash part is busy with work"),
          "another client's flashing, then a busy part: both said");
    // a busy part, another client's flashing, a busy part again: the second wait is one of its own - the other's 100 s
    // are not the part's, neither in what is said nor against the two minutes
    bench.probe.othersFlashBegins
      = FakeProbe::OthersFlashBegin{.after = 2, .session = other.welcome().session};
    bench.probe.othersFlashingEndsAfter = 5'000;     // a FlashBegin every 20 ms
    bench.probe.flashBeginBusy          = 2 + 120;   // and one every 250 ms
    bench.said.clear();
    CHECK(failure([&] { t.flash(image.path()); }).empty(), "flashed after both waits");
    CHECK(bench.probe.flashBeginBusy == 0 && !bench.probe.othersFlashBegins,
          "(the other's flashing came between the part's refusals)");
    CHECK(saidAny(bench.said, "the target is this printer's again after 100")
            && saidAny(bench.said, "the flash part is ready after 30000 ms"),
          "each wait said with its own time");
    CHECK(std::ranges::count_if(
            bench.said,
            [](std::string const& m) { return m.contains("the target's flash part is busy with"); })
            == 2,
          "and the busy part each time");

    // a probe whose plan wants a sector the image has not: nothing of it is sent
    HexFile const half{"probe_flash_plan_more",
                       {HexPiece{.address = flashAt, .data = countingBytes(sectors(2), 4)}}};
    bench.probe.flashPlanWantsMore = 0x8000;
    auto const writes              = bench.probe.flashWrites.size();
    CHECK(failure([&] {
              t.flash(half.path());
          }).contains("the probe wants sectors of the unit at 0x10000000 the image does not have"),
          "refused");
    CHECK(bench.probe.flashWrites.size() == writes && !bench.probe.flashing(),
          "nothing sent; ended");
}

void flashBeyondSize() {
    Bench bench;
    bench.probe.addFlash(flashAt, bigFlash, sectorBytes);
    auto          t = bench.transport();
    HexFile const beyond{
      "probe_flash_beyond_size",
      {HexPiece{.address = flashAt + bigFlash - 4, .data = countingBytes(5, 0xA0)}}};
    auto const what = failure([&] { t.flash(beyond.path()); });
    CHECK(what.contains("beyond the flash's 1048576 bytes"),
          "a byte beyond the flash the probe knows: refused");
    CHECK(bench.probe.flashPlans.empty() && bench.probe.flashWrites.empty()
            && bench.probe.flashEnds == 1 && !bench.probe.flashing(),
          "before anything is planned; the flashing ended");
    bench.probe.flashSizeFrom = FlashSizeFrom::unknown;
    auto const unknown        = failure([&] { t.flash(beyond.path()); });
    CHECK(!unknown.empty() && bench.probe.flashPlans.size() == 2 && bench.probe.flashWrites.empty(),
          "a flash of a size the probe does not know: planned, and its unit there refused by the "
          "probe");
    CHECK(unknown.contains("no row") && unknown.contains("ef 40 16")
            && unknown.contains("not proven"),
          "the line names the part's id, and why: no row, its size not proven to reach the unit");
    // a part with a row whose unit is refused badRequest: no size question - the refusal as it came
    bench.probe.flashSizeFrom = FlashSizeFrom::row;
    HexFile const inside{"probe_flash_inside",
                         {HexPiece{.address = flashAt, .data = countingBytes(5, 0xA1)}}};
    bench.probe.flashRefusals.push_back(FakeProbe::FlashRefusal{.sector = flashAt,
                                                                .stage  = FlashStage::plan,
                                                                .why    = Failure::badRequest});
    auto const rowed = failure([&] { t.flash(inside.path()); });
    CHECK(
      rowed.contains("does not take this request now") && !rowed.contains("no row"),
      "a unit of a part with a row refused badRequest: the probe's refusal, not a size question");
    CHECK(bench.said.empty() || !bench.said.back().starts_with("flashed"), "nothing said flashed");
}

void transportFlashRefusals() {
    Bench bench;
    bench.probe.addFlash(flashAt, flashBytes, sectorBytes);
    auto t = bench.transport();
    CHECK(failure([&] { t.flash("/nonexistent/probe_flash.hex"); }).contains("cannot open"),
          "a file that is not there: refused");
    HexFile const text{"probe_flash_text", std::string_view{"this is no image\n"}};
    CHECK(failure([&] { t.flash(text.path()); }).contains("not a record"),
          "a file that is no Intel HEX");
    HexFile const empty{"probe_flash_empty", std::initializer_list<HexPiece>{}};
    CHECK(failure([&] { t.flash(empty.path()); }).contains("no byte to write"),
          "an image without a byte");
    CHECK(bench.probe.flashBegins == 0 && bench.probe.resets == 0,
          "none of them asks anything of the probe");

    HexFile const below{"probe_flash_below",
                        {HexPiece{.address = flashAt - 8, .data = countingBytes(16, 0)}}};
    CHECK(failure([&] { t.flash(below.path()); }).contains("below the target's flash"),
          "an image that begins below the flash: refused");
    CHECK(bench.probe.flashBegins == 1 && bench.probe.flashEnds == 1
            && bench.probe.flashWrites.empty() && !bench.probe.flashing(),
          "once the probe said where its flash is, before a sector is sent; the flashing ended");
    CHECK(bench.probe.resets == 1 && !bench.probe.lastReset.haltAtVector && !bench.probe.halted,
          "and the target reset to run: no core is left halted in the probe's routines");

    HexFile const image{"probe_flash_image",
                        {HexPiece{.address = flashAt, .data = countingBytes(32, 0)}}};
    bench.probe.flashSector = 2 * Limit::flashData;
    bench.probe.flashBlock  = 16 * bench.probe.flashSector;
    CHECK(failure([&] { t.flash(image.path()); }).contains("sectors of 8192 bytes"),
          "a sector larger than a FlashData carries: refused");
    CHECK(bench.probe.flashEnds == 2 && bench.probe.flashWrites.empty(),
          "before a sector is sent; the flashing ended");
    bench.probe.flashSector = sectorBytes;
    bench.probe.flashBlock  = 17 * sectorBytes;
    CHECK(failure([&] { t.flash(image.path()); }).contains("a FlashPlan names 16 sectors at most"),
          "units of more sectors than a FlashPlan names: refused");
    bench.probe.flashBlock = 16 * sectorBytes;

    auto const resets           = bench.probe.resets;
    bench.probe.flashBeginFails = Failure::timeout;
    CHECK(failure([&] { t.flash(image.path()); }).contains("making the flash ready"),
          "a FlashBegin the probe refuses: its reason");
    CHECK(bench.probe.flashEnds == 3 && bench.probe.flashBegins == 3 && !bench.probe.flashing(),
          "no flashing to end: the transport sends no FlashEnd");
    CHECK(bench.probe.resets == resets + 1 && !bench.probe.halted,
          "the probe reset the target to run itself, as behind a flashing whose client left");
    bench.probe.flashSize = 0;
    CHECK(failure([&] { t.flash(image.path()); }).contains("the probe cannot do this"),
          "a target whose flash the probe does not know: refused");
    CHECK(bench.probe.resets == resets + 2 && !bench.probe.halted && !bench.probe.flashing(),
          "and reset to run as well");
    bench.probe.flashSize = flashBytes;
    t.flash(image.path());
    CHECK(bench.probe.flashWrites.size() == 1 && bench.probe.flashProgrammed == 1,
          "the transport lives on: the next image that fits is written");
}

void transportFlashFailures() {
    Bench         bench;
    HexFile const image{"probe_flash_three",
                        {HexPiece{.address = flashAt, .data = countingBytes(sectors(3), 3)}}};
    HexFile const other{"probe_flash_other",
                        {HexPiece{.address = flashAt, .data = countingBytes(sectors(3), 9)}}};
    bench.probe.addFlash(flashAt, flashBytes, sectorBytes);
    {
        auto t = bench.transport();
        bench.probe.flashRefusals.push_back(FakeProbe::FlashRefusal{.sector = flashAt,
                                                                    .stage  = FlashStage::plan,
                                                                    .why    = Failure::timeout});
        auto const what = failure([&] { t.flash(image.path()); });
        CHECK(what.contains("making the flash ready") || what.contains("timeout") || !what.empty(),
              "a FlashPlan the probe refuses: the flashing fails");
        CHECK(bench.probe.flashWrites.empty() && bench.probe.flashEnds == 1
                && !bench.probe.flashing() && !bench.probe.lastReset.haltAtVector
                && !bench.probe.halted,
              "nothing sent behind it; ended, the target reset to run");
        t.flash(image.path());
        CHECK(same(flashOf(bench.probe, flashAt, sectors(3)), countingBytes(sectors(3), 3)),
              "the next attempt on the same connection writes it all");

        // a probe that answers each flash request only late: its answers are waited for
        bench.probe.flashAnswersTake = 3s;
        t.flash(other.path());
        CHECK(same(flashOf(bench.probe, flashAt, sectors(3)), countingBytes(sectors(3), 9)),
              "answers 3 s late, within the probe's patience: flashed");
        bench.probe.flashAnswersTake = {};

        // the connection lost while a sector is on its way
        bench.probe.cutAtFlashData = flashAt + sectorBytes;
        auto const resets          = bench.probe.resets;
        CHECK(throws<LinkError>([&] { t.flash(image.path()); }),
              "the link lost in the middle of a flashing: a LinkError");
        CHECK(bench.probe.flashAbandoned == 1 && !bench.probe.flashing()
                && bench.probe.resets == resets + 1 && !bench.probe.halted,
              "the probe ended the flashing itself and reset the target to run");
        CHECK(saidAny(bench.errors, "the probe ends it itself"), "said");
        CHECK(throws<LinkError>([&] { t.flash(other.path()); }),
              "and the transport is dead for good");
    }
    auto t = bench.transport();
    t.flash(image.path());
    CHECK(same(flashOf(bench.probe, flashAt, sectors(3)), countingBytes(sectors(3), 3)),
          "a new connection flashes the image whole");
}

// The fake probe's flashing as the wire describes it (FlashBegin to FlashEnd): what it refuses, the target the
// flashing client's alone, the others told.
void flashExclusive() {
    FakeProbe probe;
    probe.addRegion(ram, 0x100);
    probe.addFlash(flashAt, flashBytes, sectorBytes);
    auto       a = std::make_unique<Client>(probe.control(), "flasher");
    Client     b{probe.control(), "other"};
    auto const attach
      = W::Attach{.chip = Chip::rp2350, .core = 0, .speedCap = 1000 * si::kilo<si::hertz>};
    a->call(attach);
    b.call(attach);
    a->openStream(probe.stream());
    b.openStream(probe.stream());
    W::Access read{};
    read.ops.push_back(AccessOp{.kind = AccessKind::read, .address = ram, .size = 4});
    auto const sector = [](std::uint32_t address, std::size_t size) {
        std::vector<std::byte> data(size, std::byte{0x5A});
        auto const             crc = uc_log::printer::crc32(std::span<std::byte const>{data});
        return W::FlashData{.address = address, .crc = crc, .data = std::move(data)};
    };
    auto const plan = [&](std::uint32_t address, std::uint16_t present) {
        W::FlashPlan request{.address = address, .present = present, .crcs = {}};
        for(unsigned n = 0; n != 16; ++n) {
            if(((std::uint32_t{present} >> n) & 1U) != 0) {
                request.crcs.push_back(
                  uc_log::printer::crc32(std::span<std::byte const>{sector(0, sectorBytes).data}));
            }
        }
        return request;
    };

    CHECK(refusedWith([&] { a->call(sector(flashAt, sectorBytes)); }) == Failure::badRequest
            && refusedWith([&] { a->call(W::FlashEnd{}); }) == Failure::badRequest
            && refusedWith([&] { a->call(W::FlashSync{}); }) == Failure::badRequest,
          "flash requests without a FlashBegin: refused");
    {
        Client core1{probe.control(), "core1"};
        core1.call(W::Attach{.chip = Chip::rp2350, .core = 1, .speedCap = attach.speedCap});
        CHECK(refusedWith([&] { core1.call(W::FlashBegin{}); }) == Failure::badRequest
                && probe.flashBegins == 0 && !probe.flashing(),
              "a FlashBegin from core 1: refused, the routines run on core 0");
    }
    auto const begun = a->call(W::FlashBegin{});
    CHECK(begun.base == flashAt && begun.sector == sectorBytes && begun.block == 16 * sectorBytes
            && begun.size == flashBytes && begun.slots == 4 && begun.patience == 7500ms,
          "begun: where the flash is, its sectors and units, the stages and the probe's patience");
    CHECK(probe.flashing() && probe.halted, "the core halted for it");
    CHECK(refusedWith([&] { b.call(read); }) == Failure::busy
            && refusedWith([&] { b.call(W::Halt{}); }) == Failure::busy
            && refusedWith([&] { b.call(W::FlashBegin{}); }) == Failure::busy,
          "the other client's requests about the target: busy");
    CHECK(b.call(W::Status{}).attached && probe.busyRefusals == 3,
          "what is not about the target is answered");
    CHECK(b.call(W::Settings{}) == probe.settings
            && refusedWith([&] { b.call(W::Reboot{}); }) == Failure::busy && probe.reboots == 0
            && probe.busyRefusals == 4,
          "the settings read; a Reboot waits for the FlashEnd (the target is in the routines)");
    CHECK(refusedWith([&] { a->call(read); }) == Failure::badRequest
            && refusedWith([&] { a->call(W::Detach{}); }) == Failure::badRequest
            && refusedWith([&] { a->call(W::FlashBegin{}); }) == Failure::badRequest,
          "the flashing client's own other requests: FlashEnd first");
    CHECK(a->call(W::Status{}).attached, "but what touches no target is answered");
    auto const        told   = b.nextBlock(Clock::now() + 50ms);
    auto const* const begins = told ? std::get_if<W::SessionEvent>(&told->body) : nullptr;
    CHECK(begins != nullptr && begins->what == SessionChange::flashBegin && begins->session == 1
            && begins->client == "flasher",
          "the other is told who flashes");
    CHECK(!a->nextBlock(Clock::now() + 50ms).has_value(),
          "the flashing client is not told its own doing");

    CHECK(refusedWith([&] { a->call(plan(flashAt + 0x1000, 1)); }) == Failure::badRequest
            && refusedWith([&] { a->call(plan(flashAt + flashBytes, 1)); }) == Failure::badRequest,
          "a FlashPlan off a unit's beginning, or beyond the flash: refused");
    auto planOf = plan(flashAt, 0b11);
    planOf.crcs.pop_back();
    CHECK(refusedWith([&] { a->call(planOf); }) == Failure::badRequest, "a CRC missing: refused");
    auto const planned = a->call(plan(flashAt, 0b11));
    CHECK(planned.wanted == 0b11 && planned.erase[0] == FlashErase::sectors
            && planned.erase[1] == FlashErase::none,
          "planned: both sectors differ, erased as sectors");
    CHECK(refusedWith([&] { a->call(sector(flashAt + 0x2000, sectorBytes)); })
            == Failure::badRequest,
          "a FlashData of a sector no plan wants: refused");
    CHECK(refusedWith([&] { a->call(sector(flashAt + 1, sectorBytes)); }) == Failure::badRequest
            && refusedWith([&] { a->call(sector(flashAt + 0x1000, sectorBytes - 1)); })
                 == Failure::badRequest,
          "off a sector's beginning, or less than a sector: refused");
    auto wrong = sector(flashAt + 0x1000, sectorBytes);
    ++wrong.crc;
    CHECK(refusedWith([&] { a->call(wrong); }) == Failure::corrupt,
          "a FlashData whose CRC differs: corrupt");
    CHECK(refusedWith([&] { a->call(plan(flashAt, 0b11)); }) == Failure::badRequest,
          "planning is over with the first FlashData");
    a->call(sector(flashAt + 0x1000, sectorBytes));
    CHECK(a->call(W::FlashSync{}).pending <= 1, "synced");
    while(a->call(W::FlashSync{}).pending != 0) {}
    std::vector<std::byte> const bytes(sectorBytes, std::byte{0x5A});
    CHECK(refusedWith([&] {
              a->call(W::FlashVerify{.address = flashAt, .present = 0b11, .sha256 = {}});
          }) == Failure::badRequest,
          "a FlashVerify with the first sector before the rest is verified: refused");
    a->call(W::FlashVerify{.address = flashAt, .present = 0b10, .sha256 = sha256Of(bytes)});
    a->call(sector(flashAt, sectorBytes));
    while(a->call(W::FlashSync{}).pending != 0) {}
    a->call(W::FlashVerify{.address = flashAt, .present = 0b01, .sha256 = sha256Of(bytes)});
    W::FlashEnded ended = a->call(W::FlashEnd{.halt = true});
    while(ended.pending) {
        Clock::sleep_for(10ms);
        ended = a->call(W::FlashEnd{.halt = true});
    }
    CHECK(ended.sectors == 2 && ended.programmed == 2 && ended.erasedSectors == 2 && !ended.fault,
          "the end: the sectors planned, programmed, erased, no fault");
    CHECK(!probe.flashing() && probe.halted,
          "the target everyone's again, the core halted at its vector");
    auto const        end  = b.nextBlock(Clock::now() + 50ms);
    auto const* const ends = end ? std::get_if<W::SessionEvent>(&end->body) : nullptr;
    CHECK(ends != nullptr && ends->what == SessionChange::flashEnd && ends->client == "flasher",
          "the other is told the end");
    auto const        resetBlock = b.nextBlock(Clock::now() + 50ms);
    auto const* const resetSeen
      = resetBlock ? std::get_if<W::TargetEvent>(&resetBlock->body) : nullptr;
    CHECK(resetSeen != nullptr && resetSeen->what == TargetChange::resetSeen,
          "then the FlashEnd's reset");
    CHECK(b.call(read).data.size() == 4, "and its requests are answered again");

    // a flashing that ends before every unit is verified
    a->call(W::FlashBegin{});
    static_cast<void>(b.nextBlock(Clock::now() + 50ms));
    auto plan2 = plan(flashAt, 0b100);
    plan2.crcs[0] ^= 1U;
    a->call(plan2);
    a->call(sector(flashAt + 0x2000, sectorBytes));
    ended = a->call(W::FlashEnd{});
    while(ended.pending) {
        Clock::sleep_for(10ms);
        ended = a->call(W::FlashEnd{});
    }
    CHECK(ended.fault && ended.fault->stage == FlashStage::unverified, "ended unverified");
    auto const        failed  = b.nextBlock(Clock::now() + 50ms);
    auto const* const failure = failed ? std::get_if<W::SessionEvent>(&failed->body) : nullptr;
    CHECK(failure != nullptr && failure->what == SessionChange::flashFailed,
          "the other is told flashFailed");
    auto const        ran  = b.nextBlock(Clock::now() + 50ms);
    auto const* const runs = ran ? std::get_if<W::SessionEvent>(&ran->body) : nullptr;
    CHECK(runs != nullptr && runs->what == SessionChange::resetEnd,
          "then resetEnd: the probe's closing reset let the target run");
    static_cast<void>(b.nextBlock(Clock::now() + 50ms));   // the reset behind it

    // a client that goes away while it flashes, the chip erasing
    a->call(W::FlashBegin{});
    static_cast<void>(b.nextBlock(Clock::now() + 50ms));
    auto plan3 = plan(flashAt, 0b11);
    plan3.crcs[1] ^= 1U;
    CHECK(a->call(plan3).wanted == 0b10, "a sector that differs");
    a->call(sector(flashAt + 0x1000, sectorBytes));
    auto const resets = probe.resets;
    a.reset();
    CHECK(probe.flashAbandoned == 1 && !probe.flashing() && probe.resets == resets + 1
            && !probe.halted,
          "the probe ends its flashing and resets the target to run");
    auto const        first  = b.nextBlock(Clock::now() + 50ms);
    auto const        second = b.nextBlock(Clock::now() + 50ms);
    auto const        third  = b.nextBlock(Clock::now() + 50ms);
    auto const* const gone   = first ? std::get_if<W::SessionEvent>(&first->body) : nullptr;
    auto const* const ended2 = second ? std::get_if<W::SessionEvent>(&second->body) : nullptr;
    auto const* const reset  = third ? std::get_if<W::TargetEvent>(&third->body) : nullptr;
    CHECK(gone != nullptr && gone->what == SessionChange::flashFailed && ended2 != nullptr
            && ended2->what == SessionChange::resetEnd && reset != nullptr
            && reset->what == TargetChange::resetSeen,
          "the other is told the flashing failed, the reset that let it run, then the reset seen");
}

void transportFlashOfAnother() {
    Bench bench;
    bench.probe.addFlash(flashAt, flashBytes, sectorBytes);
    Client other{bench.probe.control(), "other"};
    other.call(W::Attach{.chip = Chip::rp2350, .core = 0, .speedCap = 1000 * si::kilo<si::hertz>});
    other.call(W::FlashBegin{});
    bench.probe.othersFlashingEndsAfter = 3;
    auto const before                   = Clock::now();
    auto       t                        = bench.transport();
    CHECK(bench.probe.busyRefusals == 3 && Clock::now() - before == 60ms,
          "while another client flashes, the attach is asked again until the target is free");
    CHECK(saidAny(bench.said, "keeps the target for another of its clients")
            && saidAny(bench.said, "the target is this printer's again after 60 ms"),
          "said: that it waits, and when it is over");

    other.call(W::FlashBegin{});
    bench.probe.othersFlashingEndsAfter = 2;
    HexFile const image{"probe_flash_after_another",
                        {HexPiece{.address = flashAt, .data = countingBytes(8, 0)}}};
    t.flash(image.path());
    CHECK(bench.probe.busyRefusals == 5 && bench.probe.flashBegins == 3
            && bench.probe.flashStored == 1,
          "a flash of its own waits the same way");

    other.call(W::FlashBegin{});
    auto const from = Clock::now();
    CHECK(refusedWith([&] { static_cast<void>(t.isHalted()); }) == Failure::busy,
          "a flashing that does not end: refused in the end");
    CHECK(Clock::now() - from >= 120s && Clock::now() - from < 121s, "after two minutes");
    CHECK(saidAny(bench.errors, "for 120 s: this printer's requests about it fail"), "said so");
    auto const after = Clock::now();
    auto const halts = bench.probe.busyRefusals;
    CHECK(refusedWith([&] { t.resetTarget(); }) == Failure::busy
            && refusedWith([&] { t.go(); }) == Failure::busy && Clock::now() == after
            && bench.probe.busyRefusals == halts + 2,
          "the requests behind it (a retry's reset and go): "
          "refused at once, not after two minutes each");
    other.call(W::FlashEnd{.halt = true});
    CHECK(t.isHalted(),
          "the target free again: answered (the core halted at its vector by the FlashEnd)");
    other.call(W::FlashBegin{});
    bench.probe.othersFlashingEndsAfter = 2;
    auto const again                    = Clock::now();
    static_cast<void>(t.isHalted());
    CHECK(Clock::now() - again == 40ms && bench.probe.busyRefusals == halts + 4,
          "a request answered ends that: the next flashing of another is waited for again");
}

// The log while another client of the probe flashes the target: the probe refuses what touches it (busy) until the
// flashing's end - what goes down waits, a drain hands out what the probe read before, and the session goes on; the
// flashing's end ends it.
void pumpWhileAnotherFlashes() {
    PumpBench b;
    auto&     probe = b.bench.probe;
    probe.addFlash(flashAt, flashBytes, sectorBytes);
    CHECK(b.open(), "a source");
    if(!b.source) { return; }
    Client flasher{probe.control(), "flasher"};
    flasher.call(
      W::Attach{.chip = Chip::rp2350, .core = 0, .speedCap = 1000 * si::kilo<si::hertz>});
    CHECK(b.log(30), "30 bytes logged");
    flasher.call(W::FlashBegin{});
    std::array<std::byte, 8> typed{};
    typed.fill(std::byte{0x42});
    auto const  busy = probe.busyRefusals;
    std::size_t written{};
    CHECK(!throws<std::exception>([&] { written = b.source->rttWrite(0, typed); }) && written == 0
            && probe.busyRefusals > busy,
          "input for the target while another flashes it: refused there, none taken, no error");
    std::vector<std::span<std::byte>> passed;
    CHECK(!throws<std::exception>([&] { passed = b.source->drain(b.outs()); })
            && b.got(passed[0], 30),
          "a drain: what the probe read before the flashing, no error");
    auto const requests = probe.requests;
    CHECK(b.source->rttWrite(0, typed) == 0 && b.source->drain(b.outs())[0].empty()
            && probe.requests == requests,
          "and asked no more until the flashing is over");
    CHECK(!b.source->reinitSeen() && b.errors.empty(), "the session goes on");
    flasher.call(W::FlashEnd{});
    static_cast<void>(b.source->readPass(b.outs()));
    CHECK(b.source->reinitSeen(), "the flashing's end ends it");
    CHECK(b.open() && b.source && b.source->rttWrite(0, typed) == typed.size(),
          "the next session: what goes down is taken again");
}

void transportRamImage() {
    Bench                   bench;
    auto                    t     = bench.transport();
    constexpr std::uint32_t table = ram + 0x100;
    std::vector<std::byte>  vectors;
    uc_log::printer::appendLe32(vectors, 0x2000'7F00);
    uc_log::printer::appendLe32(vectors, ram + 0x201);
    auto const    code = countingBytes(5000, 0x11);   // more than one access writes
    HexFile const image{
      "probe_ram_image",
      {HexPiece{.address = table, .data = vectors},
        HexPiece{.address = ram + 0x1000, .data = code}}
    };
    JLink::RamImageStart const start{.vectorTable = table,
                                     .initialSp   = 0x2000'7F00,
                                     .resetVector = ram + 0x201};
    constexpr std::uint32_t    vtor = 0xE000'ED08;
    auto const                 nvic = [&](std::uint32_t from) {
        return std::ranges::count_if(bench.probe.wordWrites, [&](WriteWord const& w) {
            return w.address >= from && w.address < from + 0x40 && w.value == 0xFFFF'FFFF;
        });
    };

    t.flashRamImage(image.path(), start);
    CHECK(bench.probe.resets == 1 && bench.probe.lastReset.haltAtVector,
          "the target reset and halted at its reset vector");
    CHECK(bench.probe.word(table) == 0x2000'7F00 && bench.probe.word(table + 4) == ram + 0x201
            && same(std::span<std::byte const>{bench.probe.regions.at(ram)}.subspan(0x1000, 5000),
                    code),
          "the image in RAM");
    CHECK(bench.probe.word(vtor) == table, "VTOR on the image's vector table");
    CHECK(bench.probe.registers[17] == 0x2000'7F00 && bench.probe.registers[16] == 0x0100'0000
            && bench.probe.registers[15] == ram + 0x200,
          "SP_main from word 0, xPSR with the Thumb bit, the core goes on at word 1 without it");
    CHECK(nvic(0xE000'E180) == 16 && nvic(0xE000'E280) == 16,
          "every NVIC_ICERn and NVIC_ICPRn of an Armv8-M core written");
    CHECK(!bench.probe.halted, "and the core runs");
    CHECK(bench.said.back() == "RAM image started: VTOR 0x20000100, MSP 0x20007f00, PC 0x20000200",
          "said");

    bench.probe.setWord(FakeProbe::cpuidAddress, 0x410C'C601);   // ARCHITECTURE 0xC
    bench.probe.wordWrites.clear();
    t.flashRamImage(image.path(), start);
    CHECK(nvic(0xE000'E180) == 1 && nvic(0xE000'E280) == 1, "an Armv6-M core: one of each");

    // the target holds other words at the table than the image says it starts with
    bench.probe.setWord(vtor, 0);
    auto const what = failure([&] {
        t.flashRamImage(image.path(),
                        JLink::RamImageStart{.vectorTable = table,
                                             .initialSp   = 0x2000'7000,
                                             .resetVector = ram + 0x201});
    });
    CHECK(what.contains("after the download") && bench.probe.halted,
          "a download that did not land: no jump into it, the core halted");
    CHECK(failure([&] {
              t.flashRamImage("/nonexistent/probe_ram.hex", start);
          }).contains("cannot open"),
          "a file that is not there: refused");
}

// A long read while another client flashes: the refusals come in the middle of a pipelined batch, and the read goes
// on from the first chunk not taken once the target is free.
void transportReadOfAnother() {
    Bench                   bench;
    constexpr std::size_t   size = 0x1'2345;   // 19 chunks: batches of 8, 8 and 3
    constexpr std::uint32_t from = ram + 3;
    bench.probe.addRegion(ram, size + 0x100);
    {
        // no byte repeats at a distance of a chunk: a chunk read twice or skipped shows
        auto& bytes = bench.probe.regions.at(ram);
        for(std::size_t i = 0; i != bytes.size(); ++i) {
            bytes[i] = static_cast<std::byte>((i + (i / Limit::accessBytes) * 37) & 0xFFU);
        }
    }
    auto   t = bench.transport();
    Client other{bench.probe.control(), "other"};
    other.call(W::Attach{.chip = Chip::rp2350, .core = 0, .speedCap = 1000 * si::kilo<si::hertz>});
    // the second batch's third chunk is the first refused, and the five behind it too; the next ask finds it free
    bench.probe.othersFlashBegins
      = FakeProbe::OthersFlashBegin{.after = 10, .session = other.welcome().session};
    bench.probe.othersFlashingEndsAfter = 6;
    auto const             accesses     = bench.probe.accesses;
    auto const             before       = Clock::now();
    std::vector<std::byte> out(size);
    t.readMemory(from, out);
    CHECK(std::ranges::equal(out, std::span{bench.probe.regions.at(ram)}.subspan(3, size)),
          "every byte, in its place");
    CHECK(bench.probe.busyRefusals == 6 && !bench.probe.flashing(),
          "refused in the middle of a batch, until the other's flashing ended");
    CHECK(bench.probe.accesses - accesses == 19, "each chunk answered once");
    CHECK(Clock::now() - before == 20ms, "one pause");
    CHECK(saidAny(bench.said, "keeps the target for another of its clients")
            && saidAny(bench.said, "the target is this printer's again after 20 ms"),
          "said: that it waits, and when it is over");
}

// Another client flashes while a RAM image is loaded: what was written is gone with the target's RAM and the reset
// behind that flashing - the image is not started, and the next attempt loads it whole.
void transportRamImageOfAnother() {
    Bench                   bench;
    auto                    t     = bench.transport();
    constexpr std::uint32_t table = ram + 0x100;
    std::vector<std::byte>  vectors;
    uc_log::printer::appendLe32(vectors, 0x2000'7F00);
    uc_log::printer::appendLe32(vectors, ram + 0x201);
    HexFile const image{
      "probe_ram_image_of_another",
      {HexPiece{.address = table, .data = vectors},
        HexPiece{.address = ram + 0x1000, .data = countingBytes(3 * Limit::accessBytes, 0x22)}}
    };
    JLink::RamImageStart const start{.vectorTable = table,
                                     .initialSp   = 0x2000'7F00,
                                     .resetVector = ram + 0x201};
    Client                     other{bench.probe.control(), "other"};
    other.call(W::Attach{.chip = Chip::rp2350, .core = 0, .speedCap = 1000 * si::kilo<si::hertz>});
    // the reset, the core's status and the CPUID read are answered; the NVIC's first write waits for the other's
    // flashing
    bench.probe.othersFlashBegins
      = FakeProbe::OthersFlashBegin{.after = 3, .session = other.welcome().session};
    bench.probe.othersFlashingEndsAfter = 2;
    auto const what                     = failure([&] { t.flashRamImage(image.path(), start); });
    CHECK(what.contains("RAM image not started: another client of the probe flashed the target"),
          "not started, and why");
    CHECK(bench.probe.busyRefusals == 2 && !bench.probe.flashing(),
          "the other's flashing came between");
    CHECK(bench.probe.registers[15] != ram + 0x200, "the core was not sent into the image");

    auto const requests = bench.probe.requests;
    t.flashRamImage(image.path(), start);
    CHECK(bench.probe.registers[15] == ram + 0x200 && !bench.probe.halted,
          "the next attempt loads and starts it");

    // A flashing begun and ended between two of the sequence's requests: nothing is refused, only the core shows it.
    // Its client's reset lets the core run from the flash, or halts it at the flash image's vector (as a printer's
    // flash does). Before the first request it is the reset's to repair; before the Go, the last, it falls into the one
    // gap there is (flashRamImage). Before each one between: not started - or, with the core halted, before the
    // registers are set up (the core's status, the first register write), started, the setup being behind it.
    auto const     asked   = bench.probe.requests - requests;
    auto const     begins  = bench.probe.flashBegins;
    unsigned const refused = bench.probe.busyRefusals;
    for(bool const halts : {false, true}) {
        unsigned caught{};
        unsigned started{};
        for(unsigned before = 1; before + 1 < asked; ++before) {
            bench.probe.othersFlashBegins
              = FakeProbe::OthersFlashBegin{.after = before, .session = other.welcome().session};
            bench.probe.othersFlashingEndsAfter  = 0;
            bench.probe.othersFlashingResetHalts = halts;
            // refused or not started: either way an error, and no Go
            auto const goes = bench.probe.goes;
            if(throws<std::exception>([&] { t.flashRamImage(image.path(), start); })) {
                if(bench.probe.goes == goes) { ++caught; }
            } else if(before <= 2 && bench.probe.registers[15] == ram + 0x200
                      && bench.probe.registers[17] == 0x2000'7F00 && !bench.probe.halted)
            {
                ++started;
            }
        }
        CHECK(asked > 40 && caught + started == asked - 2 && started == (halts ? 2U : 0U),
              halts ? "the core halted by it: not started, unless it came before the setup"
                    : "the core run by it: the image not started");
    }
    CHECK(bench.probe.flashBegins - begins == 2 * (asked - 2)
            && bench.probe.busyRefusals == refused,
          "each of them came between, and nothing was refused");
    bench.probe.othersFlashingResetHalts = false;

    // one that begins at the Go: the Go is refused (busy), and not asked again behind the flashing
    bench.probe.othersFlashBegins
      = FakeProbe::OthersFlashBegin{.after = asked - 1, .session = other.welcome().session};
    bench.probe.othersFlashingEndsAfter = 1;
    CHECK(failure([&] {
              t.flashRamImage(image.path(), start);
          }).contains("RAM image not started: another client of the probe flashed the target"),
          "a flashing that begins at the Go: not started, and why");
    CHECK(bench.probe.flashing() && bench.probe.busyRefusals == refused + 1, "the Go refused once");
    t.flashRamImage(image.path(), start);
    CHECK(!bench.probe.flashing() && bench.probe.registers[15] == ram + 0x200
            && !bench.probe.halted,
          "and the next attempt, behind that flashing, starts it");
}

// A profile that runs when another client begins to flash ends there, its client told why.
void flashEndsAProfile() {
    FakeProbe probe;
    probe.addRegion(ram, 0x100);
    probe.addFlash(flashAt, flashBytes, sectorBytes);
    Client     flasher{probe.control(), "flasher"};
    Client     profiler{probe.control(), "profiler"};
    auto const attach
      = W::Attach{.chip = Chip::rp2350, .core = 0, .speedCap = 1000 * si::kilo<si::hertz>};
    flasher.call(attach);
    profiler.call(attach);
    profiler.openStream(probe.stream());
    auto const run
      = profiler.call(W::ProfileStart{.cores = 1, .mode = ProfileMode::counts, .duration = {}}).run;
    flasher.call(W::FlashBegin{});
    CHECK(!probe.profiling(), "the profile ended");
    std::optional<W::ProfileEnded> ended;
    bool                           toldFlashing{};
    for(unsigned n = 0; n != 8; ++n) {
        auto const block = profiler.nextBlock(Clock::now() + 50ms);
        if(!block) { break; }
        if(auto const* const end = std::get_if<W::ProfileEnded>(&block->body)) { ended = *end; }
        if(auto const* const event = std::get_if<W::SessionEvent>(&block->body)) {
            toldFlashing = event->what == SessionChange::flashBegin && !ended;
        }
    }
    CHECK(ended && ended->run == run && ended->why == ProfileEnd::stopped
            && ended->cores.size() == 1,
          "its client is told its end, stopped");
    CHECK(toldFlashing, "behind the flashBegin that says why");

    // a client that did not attach itself does not flash, though the probe is attached for the others
    Client stranger{probe.control(), "stranger"};
    flasher.call(W::FlashEnd{});
    CHECK(refusedWith([&] { stranger.call(W::FlashBegin{}); }) == Failure::notAttached,
          "a FlashBegin without its own Attach: refused");
}

// A printer that joins a running pump begins at a record boundary: where every ring stood at one last (a pass that
// read every ring up to its write offset), with what was read since handed to it too.
void transportJoinsAtARecord() {
    PumpBench b;
    auto&     probe = b.bench.probe;
    CHECK(b.open(), "the first printer begins the pump's session");
    if(!b.source) { return; }
    probe.passesAWork
      = 0;   // the pump's passes made here: a ring that holds more than one reads stays read in part
    CHECK(b.log(1500), "more than a pass reads of a ring");
    CHECK(probe.pumpOnce(), "a pass");
    auto passed = b.source->readPass(b.outs());
    CHECK(b.got(passed[0], 1024),
          "the first printer: the pass's 1024 bytes, the ring's rest left behind");

    PumpResume               second{};
    auto                     joining = b.bench.connect();
    std::vector<std::string> said;
    auto                     source = joining->openPump(
      PumpBench::block,
      3,
      PumpBench::epoch,
      std::nullopt,
      [&](std::uint32_t address, std::span<std::byte> out) {
          joining->readMemory(address, out);
          return true;
      },
      [&](std::string_view m) { said.emplace_back(m); },
      [&](std::string_view m) { said.emplace_back(m); },
      second);
    CHECK(source != nullptr && probe.lastRttOpened.start == PlaceStart::record,
          "a second printer joins, at a record boundary");
    CHECK(probe.lastRttOpened.told.size() == 2 && probe.lastRttOpened.told[0] == 0,
          "where the pump's session began: the pass behind it ended inside a record");
    if(!source) { return; }
    std::size_t got{};
    bool        inOrder{true};
    static_cast<void>(probe.pumpOnce());
    for(int pass = 0; pass != 8; ++pass) {
        auto const bytes = source->readPass(b.outs());
        for(auto const by : bytes[0]) {
            inOrder = inOrder && by == static_cast<std::byte>(got & 0xFFU);
            ++got;
        }
    }
    CHECK(got == 1500 && inOrder,
          "it gets the ring from its first byte: the cut pass's block, then the rest");
    CHECK(countOf(said, "no record boundary") == 0, "and nothing to say about it");
    passed = b.source->readPass(b.outs());
    CHECK(b.got(passed[0], 476), "the first printer reads on as before");

    // a ring the pump never catches up with until the history of the session is gone: the joiner's open reads
    // the rings up to their write offsets, and it begins behind that
    source.reset();
    joining.reset();
    CHECK(b.log(1500), "more than a pass reads, again");
    static_cast<void>(probe.pumpOnce());
    passed = b.source->readPass(b.outs());
    CHECK(b.got(passed[0], 1024), "one pass behind");
    bool keptUp{true};
    for(int i = 0; i != 80; ++i) {
        keptUp = keptUp && b.log(1024) && probe.pumpOnce();
        passed = b.source->readPass(b.outs());
        keptUp = keptUp && b.got(passed[0], 1024);
    }
    CHECK(keptUp, "the firmware logs as fast as the pump reads, the pump one pass behind");
    PumpResume third{};
    joining = b.bench.connect();
    said.clear();
    source = joining->openPump(
      PumpBench::block,
      3,
      PumpBench::epoch,
      std::nullopt,
      [&](std::uint32_t address, std::span<std::byte> out) {
          joining->readMemory(address, out);
          return true;
      },
      [&](std::string_view m) { said.emplace_back(m); },
      [&](std::string_view m) { said.emplace_back(m); },
      third);
    CHECK(source != nullptr && probe.lastRttOpened.start == PlaceStart::record,
          "a printer that joins then: at a record boundary, the rings read up to their write "
          "offsets for it first");
    if(source) {
        auto const bytes = source->readPass(b.outs());
        CHECK(bytes[0].empty(), "it begins behind them");
    }
    passed = b.source->readPass(b.outs());
    CHECK(b.got(passed[0], 476), "what that read is the first printer's");
    source.reset();   // (before the place it keeps)
}

// A new place the probe could not begin at a record boundary: said once, with the cause the probe gives.
void transportPlaceStarts() {
    {
        PumpBench b;
        auto&     probe   = b.bench.probe;
        probe.passesAWork = 0;   // the pump's passes made here
        CHECK(b.open(), "a printer begins the pump's session");
        CHECK(b.log(1500), "more than a pass reads of a ring");
        CHECK(probe.pumpOnce(), "a pass: 1024 of them, the ring's read offset inside a record");
        b.close();
        // the printer is gone - and the probe restarts, with all it kept: nothing more is read (a probe that went on
        // reading for the printer that is away would join the next one at a record boundary)
        probe.restart();
        b.resume = PumpResume{};
        CHECK(b.open() && probe.lastRttOpened.start == PlaceStart::readBefore,
              "the next printer begins the next session, on the read offsets the last one left");
        CHECK(countOf(b.said, "began on the read offsets a reader before it left") == 1
                && countOf(b.said, "faster than the probe catches up") == 0,
              "said once, with that cause");
        if(b.source) {
            CHECK(probe.pumpOnce(), "a pass");
            auto const passed = b.source->readPass(b.outs());
            CHECK(b.got(passed[0], 476), "the log goes on from where the last session stopped");
        }
        CHECK(b.open() && countOf(b.said, "a reader before it left") == 1,
              "back at its place, nothing to say");
    }
    {
        PumpBench b;
        b.bench.probe.startTold = PlaceStart::behind;
        CHECK(b.open() && countOf(b.said, "faster than the probe catches up") == 1
                && countOf(b.said, "a reader before it left") == 0,
              "a place at the stream's head: said, with that cause");
    }
    {
        PumpBench b;
        CHECK(b.log(100), "logged before any printer came");
        CHECK(b.open() && b.bench.probe.lastRttOpened.start == PlaceStart::record,
              "unread rings at the probe's start: at a record boundary");
        CHECK(countOf(b.said, "record boundary") == 0, "nothing to say");
    }
}

// A probe that starts again has lost what it read and had not delivered: said once, the log goes on.
void transportProbeRestarted() {
    PumpBench b;
    auto&     probe = b.bench.probe;
    CHECK(b.open(), "a source");
    if(!b.source) { return; }
    std::array<std::byte, 600>                tight{};
    std::array<std::span<std::byte>, 2> const tightOuts{tight, b.small};
    CHECK(b.log(900), "900 bytes logged");
    auto passed = b.source->readPass(tightOuts);
    CHECK(b.got(passed[0], 600), "600 of them with the reader, the pump has the rest");
    auto const run = probe.run;
    probe.restart();
    CHECK(probe.run != run, "the probe starts again");
    CHECK(throws<LinkError>([&] { static_cast<void>(b.source->readPass(b.outs())); }),
          "its connections are gone");
    CHECK(b.open(), "a new connection");
    if(!b.source) { return; }
    CHECK(countOf(b.errors, "the probe started again") == 1
            && countOf(b.errors,
                       "what it had read of the log and this printer did not have yet is lost")
                 == 1,
          "said once, with the cause");
    CHECK(!probe.lastRttOpen.resume.has_value() && probe.rttResumes == 0,
          "the old place is not named to the new run");
    b.read = static_cast<std::uint8_t>(b.read + 300U);   // read by the old run, gone with it
    CHECK(b.log(10), "the firmware logs on");
    passed = b.source->readPass(b.outs());
    CHECK(b.got(passed[0], 10), "and the log goes on");
    CHECK(b.open() && countOf(b.errors, "the probe started again") == 1,
          "the next connection to the same run says nothing of it");
}

// The probe's ProbeRestart behind every block it read, the connection cut right behind it. With a
// place kept in a file the source acknowledges what the log file has at the start of each pass - on a connection
// that is gone that throws, and the blocks the pass before could not hand out (its outs full) went with it. After the
// ProbeRestart nothing is acknowledged: every byte reaches the reader, and the next run is said as one that lost
// nothing.
void transportRestartHandsEverything() {
    auto const dir = std::filesystem::temp_directory_path()
                   / ("uc_log_probe_restart_" + std::to_string(::getpid()));
    // with a place kept in a file and without one (blocks acknowledged as they are handed out); and a source that
    // ends before it handed out what came in front of the ProbeRestart: its next run is said as one that lost
    for(bool const kept : {true, false}) {
        for(bool const whole : {true, false}) {
            std::filesystem::remove_all(dir);
            std::filesystem::create_directories(dir);
            PumpBench b;
            if(kept) { b.resume.keepIn(dir / "probe_place", "RP2350_M33_0"); }
            CHECK(b.open(), "a source");
            if(!b.source) { return; }
            CHECK(b.log(1500), "1500 bytes logged");
            b.bench.probe.leave(uc_log::probe::Restart::asked);
            std::array<std::byte, 512>                part{};
            std::array<std::byte, 512>                other{};
            std::array<std::span<std::byte>, 2> const outs{part, other};
            std::size_t                               got{};
            bool                                      threw{};
            for(int pass = 0; pass != (whole ? 8 : 1) && got < 1500; ++pass) {
                try {
                    auto const passed = b.source->readPass(outs);
                    if(!b.got(passed[0], passed[0].size())) { break; }
                    got += passed[0].size();
                    if(auto written = b.source->handedOut()) {
                        written({}, uc_log::printer::WrittenLog{});
                    }
                } catch(std::exception const&) {
                    threw = true;
                    break;
                }
            }
            CHECK(!threw && got == (whole ? 1500U : 512U),
                  "every byte the probe read before it went, a pass at a time");
            b.close();
            b.bench.probe.restart();
            CHECK(b.log(10), "the firmware logs on");
            CHECK(b.open(), "the probe's next run");
            if(whole) {
                CHECK(countOf(b.said, "it had handed everything it read") == 1
                        && countOf(b.errors, "the probe started again") == 0,
                      "said as a run that lost nothing");
            } else {
                CHECK(countOf(b.said, "it had handed everything it read") == 0
                        && countOf(b.errors, "the probe started again") == 1,
                      "ended with blocks not handed out: said as a run that lost");
            }
        }
    }
    std::filesystem::remove_all(dir);
}

// The place kept in a file as far as the log file has it, with the head of a record the decoder held unfinished: a
// printer started after one that ended goes on from there. The probe is told every block on receipt.
void transportPlaceInAFile() {
    auto const dir = std::filesystem::temp_directory_path()
                   / ("uc_log_probe_place_" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    auto const file = dir / "probe_place";
    PumpBench  b;
    auto&      probe = b.bench.probe;
    b.resume.keepIn(file, "RP2350_M33_0");
    CHECK(b.open(), "a source, its place kept in a file");
    if(!b.source) { return; }
    CHECK(!std::filesystem::exists(file), "nothing in the log yet: no file");
    CHECK(b.log(300), "300 bytes logged");
    auto passed = b.source->readPass(b.outs());
    CHECK(b.got(passed[0], 300), "with the reader");
    CHECK(
      probe.acknowledgements != 0 && probe.blocksKept() == 0,
      "acknowledged on receipt: the probe keeps none of it, though nothing is in the log file yet");
    CHECK(!std::filesystem::exists(file), "and no place in the file");
    CHECK(b.log(100), "100 more");
    passed = b.source->readPass(b.outs());
    CHECK(b.got(passed[0], 100), "with the reader, in a block of their own");
    auto written = b.source->handedOut();
    CHECK(static_cast<bool>(written), "a snapshot of the place for the log file");
    // the last 30 bytes an unfinished record in the decoder: they go into the place, beside it
    std::vector<std::byte> head;
    for(std::uint8_t i = 30; i != 0; --i) {
        head.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(b.read - i)));
    }
    if(written) { written({{.bytes = head}, {}}, uc_log::printer::WrittenLog{}); }
    static_cast<void>(b.source->readPass(b.outs()));
    CHECK(std::filesystem::exists(file), "the place in the file once the log file has the lines");
    CHECK(!std::filesystem::exists(std::filesystem::path{file}.concat(".new")), "replaced whole");

    // the printer ends: its connection is gone, a new printer starts with the file
    written = {};   // (it holds the keeper, and that the lock)
    b.close();
    b.resume = PumpResume{};
    b.resume.keepIn(file, "RP2350_M33_0");
    CHECK(b.log(20), "the firmware logs on meanwhile");
    CHECK(b.open() && probe.rttResumes == 1, "the new printer comes back to the place in the file");
    if(!b.source) { return; }
    CHECK(b.resume.carry.size() == 2 && b.resume.carry[0].bytes == head
            && b.resume.carry[1].nothing(),
          "the unfinished record's 30 bytes from the file: for the decoder, in front of the ring's "
          "next bytes");
    passed = b.source->readPass(b.outs());
    CHECK(b.got(passed[0], 20), "then what came since: none of the log twice");
    CHECK(b.errors.empty(), "nothing to report");

    // a file that is no place, one of another probe, one of a run that is over, one the probe no longer keeps
    auto const refused = [&](std::string const& text, char const* why) {
        {
            std::ofstream out{file, std::ios::trunc};
            out << text;
        }
        b.close();
        b.resume = PumpResume{};
        b.resume.keepIn(file, "RP2350_M33_0");
        b.errors.clear();
        auto const resumes = probe.rttResumes;
        bool const opened  = b.open();
        CHECK(opened && countOf(b.errors, why) == 1, why);
        CHECK(probe.rttResumes == resumes && b.resume.token != 0, "a new place instead");
        if(!b.source) { return; }
        CHECK(b.log(5), "the log goes on");
        b.read           = b.next;
        b.read           = static_cast<std::uint8_t>(b.read - 5U);
        auto const bytes = b.source->readPass(b.outs());
        CHECK(b.got(bytes[0], 5), "from where the new place begins");
    };
    KeptPlace place{
      .serial  = probe.serial,
      .run     = probe.run,
      .block   = PumpBench::block,
      .target  = "RP2350_M33_0",
      .token   = (std::uint64_t{probe.run}
          << 32U) | 0xFFFFU,
      .had     = 3,
      .said    = 3,
      .session = 1,
      .epoch   = 0,
      .fenced  = true,
      .between = false,
      .handed  = {0, 0}
    };
    refused("not a place\n", "holds no place this printer can read");
    refused(placeFile::text(place).substr(0, 40), "holds no place this printer can read");
    auto other   = place;
    other.serial = 0x1234;
    refused(placeFile::text(other), "is the place at another probe");
    other        = place;
    other.target = "RP2040_M0_0";
    refused(placeFile::text(other), "is the place on another target");
    other       = place;
    other.block = PumpBench::block + 0x40;
    refused(placeFile::text(other), "is the place in another control block");
    other     = place;
    other.run = probe.run + 1;
    refused(placeFile::text(other),
            "the probe started again since the printer before this one stopped");
    refused(placeFile::text(place),
            "the probe no longer kept the place the printer before this one left");

    // blocks the reader had and its log file not yet come again on the next connection, a boot among them: the old
    // boot's session and its end are not taken a second time
    {
        PumpBench c;
        c.resume.keepIn(dir / "probe_place_again", "RP2350_M33_0");
        CHECK(c.open() && c.log(300), "a source, its place kept in a file; 300 bytes logged");
        if(!c.source) { return; }
        auto bytes = c.source->readPass(c.outs());
        CHECK(c.got(bytes[0], 300) && c.bench.probe.acknowledgements != 0,
              "with the reader, and acknowledged on receipt");
        c.rtt.reinit(PumpBench::epoch);
        CHECK(c.log(20), "a boot nobody announced, and the new boot logs");
        bytes = c.source->readPass(c.outs());
        CHECK(c.source->reinitSeen() && bytes[0].empty(), "the boot is seen");
        CHECK(c.open() && c.source && c.bench.probe.rttResumes == 1,
              "the next connection comes back to the place");
        if(!c.source) { return; }
        bytes = c.source->readPass(c.outs());
        CHECK(
          c.got(bytes[0], 20) && !c.source->reinitSeen(),
          "the new boot's bytes from its first: the old boot's blocks the reader had are left out");
        CHECK(c.errors.empty(), "and nothing is reported lost");
    }
    std::filesystem::remove_all(dir);
}

// The printer tells the probe what it has RECEIVED, not what is in its log file: the probe's
// stream ring holds a printer's blocks until it has them, and a log file written late - a busy disk, a host that is
// slow to come to the writer - must not hold the probe back. Here the stream has room for 4 KiB of what the place
// keeps; the firmware logs 200 bytes every 10 ms for a second, the printer reads every 10 ms and its log file is
// written 300 ms late: nothing may be lost, and the probe keeps nothing the printer has.
void transportAcknowledgedOnReceipt() {
    auto const dir = std::filesystem::temp_directory_path()
                   / ("uc_log_probe_receipt_" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    PumpBench b;
    auto&     probe  = b.bench.probe;
    probe.streamRoom = 4096;
    b.resume.keepIn(dir / "probe_place", "RP2350_M33_0");
    CHECK(b.open(), "a source, its place kept in a file");
    if(!b.source) { return; }
    using Written = decltype(b.source->handedOut());
    std::deque<std::pair<Clock::time_point, Written>> late;
    std::size_t                                       refused{};
    std::size_t                                       got{};
    bool                                              inOrder{true};
    for(int tick = 0; tick != 100; ++tick) {
        if(!b.log(200)) { ++refused; }
        auto const passed = b.source->readPass(b.outs());
        inOrder           = inOrder && b.got(passed[0], passed[0].size());
        got += passed[0].size();
        if(auto written = b.source->handedOut()) {
            late.emplace_back(Clock::now() + 300ms, std::move(written));
        }
        Clock::sleep_for(10ms);
        while(!late.empty() && late.front().first <= Clock::now()) {
            late.front().second({}, uc_log::printer::WrittenLog{});
            late.pop_front();
        }
    }
    CHECK(refused == 0, "the firmware's ring never full: the probe's stream was never held back");
    CHECK(inOrder && got == std::size_t{100} * 200U, "every byte with the reader, once, in order");
    CHECK(probe.blocksKept() == 0,
          "the probe keeps nothing the printer has received, its log file 300 ms behind");
    std::filesystem::remove_all(dir);
}

// The acknowledgement on receipt is not one request a pass: a busy log read every millisecond tells the probe every
// ProbeRtt::acknowledgeEvery (each one is a turn of the probe's core in front of the pump, and a segment on its link),
// and at once where what it holds unacknowledged reaches ProbeRtt::acknowledgeBytes.
void transportAcknowledgementsBatched() {
    using Rtt = uc_log::probe::ProbeRtt<Transport>;
    PumpBench b;
    auto&     probe = b.bench.probe;
    CHECK(b.open(), "a source");
    if(!b.source) { return; }
    auto const  before = probe.acknowledgements;
    std::size_t got{};
    bool        inOrder{true};
    for(int tick = 0; tick != 100; ++tick) {
        CHECK(b.log(100), "100 bytes logged");
        auto const passed = b.source->readPass(b.outs());
        inOrder           = inOrder && b.got(passed[0], passed[0].size());
        got += passed[0].size();
        Clock::sleep_for(1ms);
    }
    auto const told = probe.acknowledgements - before;
    CHECK(inOrder && got == std::size_t{100} * 100U, "every byte with the reader, in order");
    CHECK(told >= 100ms / Rtt::acknowledgeEvery - 1 && told <= (100ms / Rtt::acknowledgeEvery) + 2,
          "the probe told every acknowledgeEvery, not on every pass");
    CHECK(probe.blocksKept() <= 12, "and what it keeps meanwhile is a few passes' blocks");
    // a burst faster than acknowledgeEvery: told once acknowledgeBytes are held, not only when the time is up
    CHECK(b.log(10), "10 bytes logged");
    Clock::sleep_for(Rtt::acknowledgeEvery);
    static_cast<void>(b.source->readPass(b.outs()));   // (told now: the time is up)
    auto const  atBurst = probe.acknowledgements;
    std::size_t burst{};
    while(burst < Rtt::acknowledgeBytes + 4096) {
        CHECK(b.log(1800), "1800 bytes logged");
        burst += b.source->readPass(b.outs())[0].size();
    }
    CHECK(probe.acknowledgements - atBurst >= 1,
          "a burst of more than acknowledgeBytes in no time: told by its bytes");
    static_assert(Rtt::acknowledgeBytes >= 4 * 1024 && Rtt::acknowledgeBytes <= 32 * 1024);
}

// A target that logs on while its printer reads, over a link whose read waits a moment for bytes (a USB transfer, 1 ms
// at least): every read brings some. A pass ends all the same - once it has a chunk of a ring full, or after
// takeTime - and hands out what it took: taken without an end, hundreds of KiB of a busy ring waited in the printer
// while a pass handed out 4 KiB, and the pump stood still behind a stream nobody acknowledged.
void transportPassEnds() {
    using Rtt = uc_log::probe::ProbeRtt<Transport>;
    for(std::size_t const aRead : {std::size_t{20}, std::size_t{1000}}) {
        PumpBench b;
        CHECK(b.open(), "a source");
        if(!b.source) { return; }
        std::size_t logged{};
        bool        goesOn{true};
        b.bench.probe.onStreamRead = [&] {
            if(!goesOn) { return; }
            Clock::sleep_for(1ms);
            if(b.log(aRead)) { logged += aRead; }
        };
        std::size_t got{};
        bool        inOrder{true};
        for(int pass = 0; pass != 20; ++pass) {
            auto const before = Clock::now();
            auto const passed = b.source->readPass(b.outs());
            CHECK(Clock::now() - before <= Rtt::takeTime + 1ms, "a pass ends in its time");
            inOrder = inOrder && b.got(passed[0], passed[0].size());
            got += passed[0].size();
            CHECK(logged - got <= b.up[0].size + b.big.size(),
                  "what waits in the printer is less than a chunk of the ring");
        }
        goesOn = false;
        for(int pass = 0; pass != 4; ++pass) {
            auto const passed = b.source->readPass(b.outs());
            inOrder           = inOrder && b.got(passed[0], passed[0].size());
            got += passed[0].size();
        }
        CHECK(inOrder && got == logged && logged > 20 * aRead, "every byte once, in order");
    }
}

// How long a pass takes what comes: takeTime while no ring's chunk is full - one pass, one log write for what trickles
// in -, takeTimeFilled once one is, whatever the other rings bring behind it. What counts is what a chunk is still
// owed: not the part of a block an earlier pass handed out.
void transportPassTakes() {
    using Rtt = uc_log::probe::ProbeRtt<Transport>;
    PumpBench b;
    CHECK(b.open(), "a source");
    if(!b.source) { return; }
    std::array const line{std::byte{0xAB}, std::byte{0xCD}};
    b.bench.probe.onStreamRead = [&] {
        Clock::sleep_for(1ms);
        CHECK(b.rtt.produce(1, line), "the second ring logs on");
    };
    std::array<std::byte, 1000> chunk{};
    auto const                  pass = [&](std::size_t size) {
        std::array<std::span<std::byte>, 2> const outs{std::span{chunk}.first(size), b.small};
        auto const                                began  = Clock::now();
        auto const                                passed = b.source->readPass(outs);
        CHECK(b.got(passed[0], passed[0].size()), "the first ring's bytes in order");
        return std::pair{Clock::now() - began, passed[0].size()};
    };
    auto const full = Rtt::takeTimeFilled + 1ms;

    auto trickle = pass(1000);
    CHECK(trickle.first >= Rtt::takeTime && trickle.first <= Rtt::takeTime + 1ms,
          "no chunk full: everything that comes within takeTime");
    CHECK(b.log(1000), "a chunk of the first ring, to the byte");
    auto const exact = pass(1000);
    CHECK(exact.second == 1000 && exact.first <= full,
          "full: the pass ends, though the second ring's blocks behind it fill nothing");
    CHECK(b.log(1500), "more than a chunk");
    auto const more = pass(1000);
    CHECK(more.second == 1000 && more.first <= full, "a chunk of it");
    auto const rest = pass(1000);
    CHECK(rest.second == 500 && rest.first >= Rtt::takeTime,
          "the 500 left do not fill one, though their block was more than one");
}

// A stream that brings more than the printer hands on, in no time: a pass takes pendingLimit and no more. The rest
// stays with the probe, whose pump then holds the target back.
void transportPassTakesSoMuch() {
    using Rtt = uc_log::probe::ProbeRtt<Transport>;
    PumpBench b;
    CHECK(b.open(), "a source");
    if(!b.source) { return; }
    std::size_t           logged{};
    constexpr std::size_t most{2 * Rtt::pendingLimit};
    b.bench.probe.onStreamRead = [&] {
        if(logged < most && b.log(1000)) { logged += 1000; }
    };
    static_cast<void>(b.source->readPass(b.outs()));
    CHECK(logged >= Rtt::pendingLimit && logged <= Rtt::pendingLimit + (8 * std::size_t{1024}),
          "pendingLimit taken, and what was on its way");
}

// Two rings: what the probe read of the second behind a block of the first that does not fit the reader's chunk any
// more waits with it. Handed out in front of it, a line of the second ring came as far ahead of the first one's as
// the printer was behind the stream - further than the merge by target time waits.
void transportRingsInStreamOrder() {
    PumpBench b;
    CHECK(b.open(), "a source");
    if(!b.source) { return; }
    std::array const line{std::byte{0xAB}, std::byte{0xCD}};
    CHECK(b.log(1500), "1500 bytes into the first ring");
    b.bench.probe.pumpOnce();
    CHECK(b.rtt.produce(1, line), "then 2 into the second");
    std::array<std::byte, 600>                tight{};
    std::array<std::span<std::byte>, 2> const outs{tight, b.small};
    for(std::size_t const left : {std::size_t{900}, std::size_t{300}}) {
        auto const passed = b.source->readPass(outs);
        CHECK(b.got(passed[0], 600), "a chunk of the first ring");
        CHECK(passed[1].empty() && b.source->moreToCome(0),
              left == 900 ? "the second's bytes wait behind the 900 of the first"
                          : "and behind its last 300");
    }
    auto const passed = b.source->readPass(outs);
    CHECK(b.got(passed[0], 300), "the rest of the first ring");
    CHECK(std::ranges::equal(passed[1], line), "and with it the second's");
}

// A connection cut before the probe heard what the printer acknowledged: the probe hands those blocks again, and the
// next source - which carries the blocks the printer had received and not done with - takes none of them twice.
void transportAcknowledgementsLost() {
    PumpBench b;
    auto&     probe = b.bench.probe;
    CHECK(b.open() && b.log(900), "a source; 900 bytes logged");
    if(!b.source) { return; }
    probe.losesAcks = true;
    std::array<std::byte, 600>                tight{};
    std::array<std::span<std::byte>, 2> const tightOuts{tight, b.small};
    auto                                      passed = b.source->readPass(tightOuts);
    CHECK(b.got(passed[0], 600),
          "600 of them with the reader, the rest received and not handed yet");
    CHECK(probe.blocksKept() != 0, "the probe did not hear the acknowledgement");
    probe.cut();
    probe.losesAcks = false;
    CHECK(throws<LinkError>([&] { static_cast<void>(b.source->readPass(b.outs())); }),
          "when the connection is cut");
    CHECK(b.log(50), "50 more");
    CHECK(b.open(), "a new connection, the same place");
    if(!b.source) { return; }
    passed = b.source->readPass(b.outs());
    CHECK(b.got(passed[0], 350), "the 300 the printer had received and the 50 new ones, each once");
    CHECK(b.errors.empty(), "nothing said lost");
    CHECK(probe.blocksKept() == 0, "and the probe told");

    // the same with a boot among the blocks handed again: its beginning is taken once, the new boot's bytes once
    CHECK(b.log(300), "300 bytes more");
    probe.losesAcks = true;
    passed          = b.source->readPass(tightOuts);
    CHECK(b.got(passed[0], 300), "with the reader");
    b.rtt.reinit(PumpBench::epoch);
    CHECK(b.log(40), "a boot, and the new boot logs");
    std::array<std::byte, 10>                 few{};
    std::array<std::span<std::byte>, 2> const fewOuts{few, b.small};
    passed = b.source->readPass(fewOuts);
    CHECK(b.source->reinitSeen() && passed[0].empty(),
          "the boot received, the old boot's source ends there");
    probe.cut();
    probe.losesAcks = false;
    CHECK(b.open() && b.source && b.source->sessionEpoch() == std::optional<std::uint32_t>{2},
          "the next connection: the new boot's session");
    if(!b.source) { return; }
    passed = b.source->readPass(b.outs());
    CHECK(b.got(passed[0], 40), "its 40 bytes, once");
    CHECK(!b.source->reinitSeen() && b.source->drain(b.outs())[0].empty(),
          "and no boot again behind them");
    CHECK(b.errors.empty(), "nothing said lost");
}

// A printer KILLED with blocks it had received and not written (its log file behind them): the probe forgot them when
// it was told of them. The next printer, from the place in the file, says how much of the stream went with the
// printer before, and its log goes on right behind - also where a boot was among what went: the new boot's bytes,
// whose offsets count from 0 again, are not taken for bytes it had.
void transportKilledPrinter() {
    auto const dir = std::filesystem::temp_directory_path()
                   / ("uc_log_probe_killed_" + std::to_string(::getpid()));
    for(bool const boot : {false, true}) {
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        auto const file = dir / "probe_place";
        PumpBench  b;
        auto&      probe = b.bench.probe;
        b.resume.keepIn(file, "RP2350_M33_0");
        CHECK(b.open() && b.log(300), "a source, its place kept in a file; 300 bytes logged");
        if(!b.source) { return; }
        auto passed = b.source->readPass(b.outs());
        CHECK(b.got(passed[0], 300), "with the reader");
        auto written = b.source->handedOut();
        if(written) { written({}, uc_log::printer::WrittenLog{}); }
        CHECK(std::filesystem::exists(file), "in the log file, the place behind them");
        CHECK(b.log(100), "100 more");
        Clock::sleep_for(uc_log::probe::ProbeRtt<Transport>::acknowledgeEvery);
        passed = b.source->readPass(b.outs());
        CHECK(b.got(passed[0], 100) && probe.blocksKept() == 0,
              "received and acknowledged, not written: the printer is killed before its log file "
              "has them");
        std::size_t after{20};
        if(boot) {
            b.rtt.reinit(PumpBench::epoch);
            CHECK(b.log(40), "a boot, and the new boot logs");
            Clock::sleep_for(uc_log::probe::ProbeRtt<Transport>::acknowledgeEvery);
            passed = b.source->readPass(b.outs());
            CHECK(b.source->reinitSeen(), "the killed printer had taken the boot's beginning too");
            after += 40;
        }
        written = {};   // (it holds the keeper, and that the lock)
        b.close();
        b.resume = PumpResume{};
        b.resume.keepIn(file, "RP2350_M33_0");
        CHECK(b.log(20), "the firmware logs on");
        probe.losesAcks = true;   // (it goes before the probe hears of what it had)
        CHECK(b.open() && probe.rttResumes == 1,
              "the next printer comes back to the place in the file");
        if(!b.source) { return; }
        b.source->begins({
          .logRings   = {0, 1},
          .unfinished = {{}, {}},
          .strings    = "the catalog",
          .log        = uc_log::printer::WrittenLog{}
        });
        passed = b.source->readPass(b.outs());
        CHECK(b.got(passed[0], after),
              boot ? "the new boot's bytes from its first: none taken for bytes the printer had"
                   : "what came since, right behind what went");
        CHECK(countOf(b.errors, "the printer before this one ended without writing") == 1
                && b.errors.size() == 1,
              "the loss said, once, and nothing else: the rings' offsets go on from the next "
              "printer's first bytes");
        CHECK(b.source->takeHole(0) && !b.source->takeHole(0),
              "bytes of ring 0 are missing in front of them: told to the decoder once");
        CHECK(!b.source->takeHole(1), "ring 1 brought none");
        auto const second = std::array<std::byte, 3>{};
        CHECK(b.rtt.produce(1, second) && b.log(5), "both rings log");
        passed = b.source->readPass(b.outs());
        CHECK(b.got(passed[0], 5) && passed[1].size() == 3 && !b.source->takeHole(0),
              "no hole in front of what follows it");
        CHECK(b.source->takeHole(1) == boot,
              "nor of a ring that lost nothing - but of another boot, where that is not known");
        // killed again, before its place moved: the same hole, and it was said
        b.close();
        b.resume = PumpResume{};
        b.resume.keepIn(file, "RP2350_M33_0");
        b.errors.clear();
        CHECK(b.open(), "a third printer, from the same place");
        if(!b.source) { return; }
        passed = b.source->readPass(b.outs());
        CHECK(!passed[0].empty() && b.errors.empty(),
              "the same hole in front of the same bytes: said already");
    }
    std::filesystem::remove_all(dir);
}

// A core that its reset holds: said as it is told, its end too - the log goes on in the same source, no error among them.
void transportHeldInReset() {
    using uc_log::probe::RttChange;
    PumpBench b;
    CHECK(b.open() && b.log(10) && b.got(b.source->readPass(b.outs())[0], 10), "a log");
    if(!b.source) { return; }
    auto const said = b.said.size();
    b.bench.probe.pumpTells(RttChange::heldInReset);
    CHECK(b.source->readPass(b.outs())[0].empty() && b.said.size() == said + 1
            && b.said.back().contains("does not come out of a reset"),
          "said");
    b.bench.probe.pumpTells(RttChange::resetOver);
    CHECK(b.log(5) && b.got(b.source->readPass(b.outs())[0], 5), "the log goes on");
    CHECK(b.said.size() == said + 2 && b.said.back().contains("reset is over") && b.errors.empty()
            && !b.source->reinitSeen(),
          "and that is said");
    // told behind bytes the reader has no room for, and the connection goes: the next source takes it again
    CHECK(b.log(30) && b.bench.probe.pumpOnce(), "more of the log");
    b.bench.probe.pumpTells(RttChange::heldInReset);
    std::array<std::span<std::byte>, 2> few{std::span{b.big}.first(10), b.small};
    CHECK(b.got(b.source->readPass(few)[0], 10), "as much as there is room for");
    CHECK(countOf(b.said, "does not come out of a reset") == 2, "said");
    if(!b.open()) { return; }
    CHECK(b.got(b.source->readPass(b.outs())[0], 20), "the rest");
    CHECK(countOf(b.said, "does not come out of a reset") == 2, "and not said again");
    // its end the same
    CHECK(b.log(30) && b.bench.probe.pumpOnce(), "more of the log");
    b.bench.probe.pumpTells(RttChange::resetOver);
    CHECK(b.got(b.source->readPass(few)[0], 10), "as much as there is room for");
    CHECK(countOf(b.said, "reset is over") == 2, "said");
    if(!b.open()) { return; }
    CHECK(b.got(b.source->readPass(b.outs())[0], 20), "the rest");
    CHECK(countOf(b.said, "reset is over") == 2, "and not said again");
}

// The journal of what a printer received is in front of everything that is done with it: of the acknowledgement, which
// makes the probe forget it, and of the bytes' way to the decoder - also where a request has to wait for room in the
// probe's stream, and behind the probe's last words. A block is in it once, whatever connection handed it out.
void transportJournalInFront() {
    auto const dir = std::filesystem::temp_directory_path()
                   / ("uc_log_probe_journal_front_" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    auto const file = dir / "probe_place";
    PumpBench  b;
    auto&      probe = b.bench.probe;
    b.resume.keepIn(file, "RP2350_M33_0");
    CHECK(b.open(), "a source, its place kept in a file");
    if(!b.source) { return; }
    b.source->begins({
      .logRings   = {0},
      .unfinished = {{.bytes = {std::byte{7}}}, {}},
      .strings    = "the catalog",
      .log        = uc_log::printer::WrittenLog{}
    });
    uc_log::probe::StreamId const stream{.serial = b.resume.serial,
                                         .run    = b.resume.run,
                                         .token  = b.resume.token};
    auto const                    positions = [&] {
        std::vector<std::uint64_t> out;
        uc_log::probe::Journal     reader;
        for(auto const& block : reader.open(file, stream)) { out.push_back(block.position); }
        return out;
    };
    auto const inIt = [&](std::optional<std::uint64_t> position) {
        auto const all = positions();
        return position && !all.empty() && all.back() >= *position;
    };
    {
        std::ifstream     in{file};
        std::string const text{std::istreambuf_iterator<char>{in}, {}};
        auto const        kept = uc_log::probe::placeFile::parse(text);
        CHECK(kept && kept->carry.at(0).bytes == std::vector<std::byte>{std::byte{7}},
              "the place from the beginning, with the head the decoder holds");
    }
    std::size_t told{};
    std::size_t early{};
    probe.onAcknowledge = [&](std::uint64_t position) {
        ++told;
        early += inIt(position) ? 0U : 1U;
    };
    CHECK(b.log(100), "the firmware logs");
    CHECK(b.got(b.source->readPass(b.outs())[0], 100), "with the reader");
    auto const before = told;
    CHECK(b.log(100) && b.got(b.source->readPass(b.outs())[0], 100) && told == before,
          "more, which the probe is not told yet");
    CHECK(inIt(b.resume.received), "in the journal all the same");
    // the stream full: the drain is refused until its blocks are taken
    probe.streamRoom = 600;
    for(int i = 0; i != 4; ++i) { CHECK(b.log(300), "and more than the stream holds"); }
    auto const drained = b.source->drain(b.outs());
    CHECK(drained[0].size() >= 600, "drained all the same");
    b.read = static_cast<std::uint8_t>(b.read + drained[0].size());
    CHECK(told > before && early == 0, "in the journal before the probe is told, every time");
    // taken and not handed out when the connection ends: the next source's, and not a second time in the journal
    probe.streamRoom.reset();
    CHECK(b.log(1500), "the firmware logs on");
    std::array<std::byte, 64>                 part{};
    std::array<std::byte, 64>                 other{};
    std::array<std::span<std::byte>, 2> const outs{part, other};
    static_cast<void>(b.source->readPass(outs));
    CHECK(b.open() && b.log(10), "another connection");
    if(!b.source) { return; }
    Clock::sleep_for(uc_log::probe::ProbeRtt<Transport>::acknowledgeEvery);
    static_cast<void>(b.source->readPass(b.outs()));
    auto const all = positions();
    CHECK(inIt(b.resume.received)
            && std::ranges::adjacent_find(all, std::ranges::greater_equal{}) == all.end(),
          "every block once, in order");
    CHECK(early == 0, "and each before the probe was told of it");
    probe.onAcknowledge = {};
    std::filesystem::remove_all(dir);
}

// A target flashed with another image since the place was kept: what the probe has of the boot the place stands in is
// the replaced image's, what it read of a boot between that one and the one that runs is nobody's to decode - left out
// and said -, and the one that runs is the new image's. Its control block may be at another address.
void transportImageReplaced() {
    auto const              dir       = std::filesystem::temp_directory_path()
                                      / ("uc_log_probe_replaced_" + std::to_string(::getpid()));
    constexpr std::uint32_t elsewhere = ram + 0x1400;
    for(bool const fromFile : {false, true}) {
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        auto const file = dir / "probe_place";
        PumpBench  b;
        auto&      probe = b.bench.probe;
        auto const begin = [&](std::optional<std::string> catalog) {
            b.source->begins({
              .logRings   = {0},
              .unfinished = {{}, {}},
              .strings    = std::move(catalog),
              .log        = uc_log::printer::WrittenLog{}
            });
        };
        b.resume.keepIn(file, "RP2350_M33_0");
        CHECK(b.open(), "a source, its place kept in a file");
        if(!b.source) { return; }
        begin("the first image");
        b.close();
        CHECK(b.log(20) && probe.pumpOnce(), "the probe reads on");
        for(int boot = 0; boot != 2; ++boot) {
            b.rtt.reinit(PumpBench::epoch);
            CHECK(b.log(30) && probe.pumpOnce(), "a boot");
            CHECK(probe.beginForAway() && probe.pumpOnce(), "which it reads for the printer too");
        }
        if(fromFile) {
            b.resume = PumpResume{};
            b.resume.keepIn(file, "RP2350_M33_0");
        }
        // the new image's block
        uc_log::test::FakeRttBlock rtt{b.memory, elsewhere, PumpBench::up, PumpBench::down};
        CHECK(b.open(elsewhere) && probe.rttResumes == 1,
              "back at the place, whatever block the image has");
        if(!b.source) { return; }
        begin({});
        CHECK(b.got(b.source->readPass(b.outs())[0], 20) && b.source->endedAtABoot()
                && b.errors.empty(),
              "the rest of the boot the place stood in");
        CHECK(b.open(elsewhere), "the next source");
        if(!b.source) { return; }
        begin("the second image");
        CHECK(b.source->readPass(b.outs())[0].empty() && countOf(b.errors, "it is left out") == 1,
              "the boot between: no byte of it, said");
        b.read = static_cast<std::uint8_t>(b.read + 30);
        CHECK(b.open(elsewhere), "and the one behind it");
        if(!b.source) { return; }
        begin("the second image");
        CHECK(b.got(b.source->readPass(b.outs())[0], 30) && b.errors.size() == 1,
              "the boot that runs");
        b.close();
        // the probe started again: it has no place, and nothing of the replaced image's
        probe.restart();
        CHECK(rtt.produce(0, std::vector<std::byte>(10)) && b.open(elsewhere), "a new place");
        if(!b.source) { return; }
        begin({});
        CHECK(b.source->readPass(b.outs())[0].empty(), "nothing in it is the replaced image's");
    }
    std::filesystem::remove_all(dir);
}

// A bench whose place stands in the first image's first boot, 20 bytes of it unread, its printer gone; then the boots
// of `builds`, each with 10 bytes more than the one before, read by the probe for the printer that is away.
struct FlashedBench : PumpBench {
    static constexpr std::uint64_t first{0x1111'2222'3333'4444U};
    static constexpr std::uint64_t other{0x5555'6666'7777'8888U};
    static constexpr std::uint64_t second{0x9999'AAAA'BBBB'CCCCU};

    std::filesystem::path dir;
    std::filesystem::path file{dir / "probe_place"};
    bool                  written{true};   // the printer's log file takes its lines
    /// Of the boot the place stands in.
    std::uint32_t firstEpoch{[this] {
        rtt.reinit(epoch, first);
        return memory.get32(epoch);
    }()};

    /// (nullopt: a boot of an image without a build id)
    FlashedBench(std::string_view                                    name,
                 std::initializer_list<std::optional<std::uint64_t>> builds)
      : dir{std::filesystem::temp_directory_path()
            / fmt::format("uc_log_probe_{}_{}",
                          name,
                          ::getpid())} {
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        CHECK(nextPrinter("the first image"), "a source, its place kept in a file");
        close();
        std::size_t count{20};
        CHECK(log(count) && bench.probe.pumpOnce(), "the probe reads on");
        for(auto const build : builds) {
            rtt.reinit(epoch, build);
            count += 10;
            CHECK(log(count) && bench.probe.pumpOnce(), "a boot");
            CHECK(bench.probe.beginForAway() && bench.probe.pumpOnce(),
                  "which it reads for the printer too");
        }
    }

    FlashedBench(FlashedBench const&)            = delete;
    FlashedBench& operator=(FlashedBench const&) = delete;

    ~FlashedBench() {
        close();
        std::error_code error;
        std::filesystem::remove_all(dir, error);
    }

    /// Another printer, which knows of the place by its file alone.
    void newPrinter() {
        close();
        resume = PumpResume{};
        resume.keepIn(file, "RP2350_M33_0");
    }

    bool nextPrinter(std::optional<std::string> catalog) {
        newPrinter();
        return nextSource(std::move(catalog));
    }

    /// The next source, its session decoding with `catalog` (nullopt: with the one the place names).
    bool nextSource(std::optional<std::string> catalog) {
        CHECK(open(), "the next source");
        if(!source) { return false; }
        source->begins({
          .logRings   = {0},
          .unfinished = {{}, {}},
          .strings    = std::move(catalog),
          .log        = written ? std::optional{uc_log::printer::WrittenLog{}}
              : std::nullopt
        });
        return true;
    }

    bool reads(std::size_t count) { return got(source->readPass(outs())[0], count); }
};

// The last boot with bytes in the log, which the place keeps for the count of those nobody read: not one whose bytes
// went by (an image nobody has the strings of), and not for a ring that carries no log.
void transportBootReadLast() {
    using F              = FlashedBench;
    auto const epochRead = [](F const& b) { return b.resume.read ? b.resume.read->epoch : 0U; };
    {
        F b{"otherring", {}};
        b.newPrinter();
        CHECK(b.open() && b.source != nullptr, "a source");
        if(!b.source) { return; }
        b.source->begins({
          .logRings   = {1},
          .unfinished = {{}, {}},
          .strings    = "the first image",
          .log        = uc_log::printer::WrittenLog{}
        });
        b.resume.read = uc_log::probe::ReadBoot{.epoch = 1, .logged = 1};
        CHECK(b.reads(20) && epochRead(b) == 1, "no log's bytes: no boot read");
    }
    {
        // begun and nothing of it handed out yet: a printer killed here has read nothing of it
        F b{"begunonly", {}};
        b.rtt.reinit(F::epoch, F::first);
        std::size_t count{30};
        CHECK(b.log(count) && b.bench.probe.pumpOnce(), "the probe sees a boot");
        b.rtt.reinit(F::epoch, F::first);   // (and the next, which has logged nothing)
        CHECK(b.bench.probe.beginForAway(), "which it begins to read for the printer");
        if(!b.nextPrinter({})) { return; }
        CHECK(b.reads(20) && epochRead(b) == b.firstEpoch, "the first boot is read");
        if(!b.nextSource("the first image")) { return; }
        CHECK(b.source->readPass(b.outs())[0].empty(), "nothing of the next one yet");
        CHECK(b.resume.epoch != b.firstEpoch, "the place stands in it");
        CHECK(epochRead(b) == b.firstEpoch, "the boot read last is the one before");
        CHECK(b.log(count) && b.bench.probe.pumpOnce(), "it logs");
        CHECK(!b.source->readPass(b.outs())[0].empty() && epochRead(b) == b.resume.epoch,
              "its first bytes: read");
    }
    F b{
      "readlast",
      {F::other, F::second}
    };
    if(!b.nextPrinter({})) { return; }
    CHECK(b.reads(20) && epochRead(b) == b.firstEpoch, "the first boot is read");
    if(!b.nextSource("the second image")) { return; }
    CHECK(b.source->readPass(b.outs())[0].empty() && countOf(b.errors, "it is left out") == 1
            && epochRead(b) == b.firstEpoch,
          "an unknown boot's bytes go by: it is not read");
    b.read = static_cast<std::uint8_t>(b.read + 30);
    if(!b.nextSource("the second image")) { return; }
    CHECK(b.reads(40) && epochRead(b) == b.firstEpoch + 4, "the boot behind it is");
}

// The target flashed while no printer was there, several boots of it read for the one that is away - the replaced
// image's, one of an image nobody has the strings of, the new one's: each boot is handed out to a source with its
// image's catalog and to no other, the one nobody knows to none.
void transportFlashedBetween() {
    using F = FlashedBench;
    F b{
      "flashed",
      {F::first, F::first, F::other, F::second, F::second}
    };
    if(!b.nextPrinter({})) { return; }
    CHECK(b.reads(20) && b.source->endedAtABoot(), "the rest of the boot the place stood in");
    for(std::size_t const bytes : {30U, 40U}) {
        if(!b.nextSource("the second image")) { return; }
        CHECK(b.source->ofAnotherImage() && b.source->readPass(b.outs())[0].empty()
                && b.source->drain(b.outs())[0].empty(),
              "a boot of the first image: not with the second one's strings");
        b.close();
        auto const image = Transport::otherImage(b.resume, "the second image");
        CHECK(image && image->strings && image->logRings == std::vector<std::uint32_t>{0},
              "its catalog is known");
        CHECK(!Transport::otherImage(b.resume, "the second image"), "said once");
        if(!b.nextSource({})) { return; }
        CHECK(!b.source->ofAnotherImage() && b.reads(bytes), "every byte of it with its own");
    }
    CHECK(b.errors.empty(), "nothing lost so far");
    if(!b.nextSource("the second image")) { return; }
    CHECK(!b.source->ofAnotherImage() && b.source->readPass(b.outs())[0].empty()
            && countOf(b.errors, "it is left out") == 1,
          "the boot of an image nobody knows: no byte of it, said");
    b.read = static_cast<std::uint8_t>(b.read + 50);
    for(std::size_t const bytes : {60U, 70U}) {
        if(!b.nextSource("the second image")) { return; }
        CHECK(b.reads(bytes), "both boots of the new image");
    }
    CHECK(b.errors.size() == 1, "and nothing else to say");
}

// A printer killed with another image's boot received and nothing of it in its journal: that boot's beginning is gone,
// which alone says its image. Its bytes behind the hole go to no decoder that has the place's strings: the boot that
// runs is read by a source with its image's, another one is left out and said - and the log goes on behind it.
void transportBootBeganInAHole() {
    using F = FlashedBench;
    for(std::size_t const boots : {1U, 2U}) {
        for(bool const wantsThePlaces :
            {true, false}) {   // (the strings the first source is given)
            F          b{boots == 1 ? "holeruns" : "holebetween", {}};
            auto const boot = [&](std::uint64_t build, std::size_t count) {
                b.rtt.reinit(F::epoch, build);
                CHECK(b.log(count) && b.bench.probe.pumpOnce(), "a boot");
                CHECK(b.bench.probe.beginForAway() && b.bench.probe.pumpOnce(), "read for it");
            };
            boot(boots == 1 ? F::second : F::other, 30);
            for(int source = 0; source != 2; ++source) {
                b.written = source == 0;
                if(source == 0 ? !b.nextPrinter({}) : !b.nextSource({})) { return; }
                static_cast<void>(b.source->readPass(b.outs()));
                Clock::sleep_for(uc_log::probe::ProbeRtt<Transport>::acknowledgeEvery);
                static_cast<void>(b.source->readPass(b.outs()));
            }
            b.close();
            CHECK(b.bench.probe.blocksKept() == 0, "taken by the printer that is killed then");
            CHECK(b.log(7) && b.bench.probe.pumpOnce(), "more of that boot");
            if(boots == 2) { boot(F::second, 40); }
            b.written = true;
            b.errors.clear();
            b.read = 50;   // (the bytes it had, gone)
            if(!b.nextPrinter(wantsThePlaces ? std::nullopt
                                             : std::optional<std::string>{"the second image"}))
            {
                return;
            }
            if(!wantsThePlaces) {
                CHECK(b.source->ofAnotherImage(), "the place's boot: not with these strings");
                b.close();
                CHECK(Transport::otherImage(b.resume, "the second image"), "but its own");
                if(!b.nextSource({})) { return; }
            }
            CHECK(b.source->readPass(b.outs())[0].empty() && b.source->drain(b.outs())[0].empty(),
                  "no byte of another image's boot with the place's strings");
            CHECK(b.source->endedAtABoot(), "and the source ends there");
            CHECK(countOf(b.errors, "ended without writing") == 1, "the hole said");
            if(boots == 2) {
                b.read = 57;
                CHECK(countOf(b.errors, "it is left out") == 1
                        && countOf(b.errors, "7 bytes of the log of that boot were left out") == 1,
                      "and the bytes behind it that nobody can read");
            }
            if(!b.nextSource("the second image")) { return; }
            CHECK(!b.source->ofAnotherImage() && b.reads(boots == 1 ? 7U : 40U),
                  "the boot that runs, with its own strings");
            CHECK(b.log(5) && b.reads(5), "and on");
            CHECK(b.resume.epoch == b.memory.get32(F::epoch) && !b.resume.between,
                  "the place stands in it");
            CHECK(b.errors.size() == (boots == 1 ? 1U : 3U), "nothing else to say");
        }
    }
}

// A boot of `build` whose beginning goes with a printer that is killed: it took what the probe had, its log has nothing
// of it. `strings`: what the killed one's sources began with.
bool beginsInAHole(FlashedBench&                     b,
                   std::uint64_t                     build,
                   std::optional<std::string> const& strings) {
    b.rtt.reinit(FlashedBench::epoch, build);
    CHECK(b.log(30) && b.bench.probe.pumpOnce(), "a boot");
    CHECK(b.bench.probe.beginForAway() && b.bench.probe.pumpOnce(), "read for it");
    for(int source = 0; source != 2; ++source) {
        b.written = source == 0;
        if(source == 0 ? !b.nextPrinter(strings) : !b.nextSource(strings)) { return false; }
        static_cast<void>(b.source->readPass(b.outs()));
        Clock::sleep_for(uc_log::probe::ProbeRtt<Transport>::acknowledgeEvery);
        static_cast<void>(b.source->readPass(b.outs()));
    }
    b.close();
    CHECK(b.bench.probe.blocksKept() == 0, "taken by the printer that is killed then");
    b.written = true;
    b.errors.clear();
    b.read = 50;   // (the first boot's 20 bytes and these 30, gone)
    return true;
}

// Bytes of a boot nobody has the strings of, left out, and the connection goes in the middle of them: the next source
// leaves out the rest of that boot, and says how much - the hole in front of it was said.
void transportLeftOutGoesOn() {
    using F = FlashedBench;
    F b{"leftout", {}};
    if(!beginsInAHole(b, F::other, {})) { return; }
    CHECK(b.log(7) && b.bench.probe.pumpOnce(), "more of that boot");
    b.bench.probe.sendsBefore = b.bench.probe.streamPosition();
    CHECK(b.log(5) && b.bench.probe.pumpOnce(),
          "and more, which the next connection does not bring");
    b.rtt.reinit(F::epoch, F::second);
    CHECK(b.log(40) && b.bench.probe.pumpOnce(), "a boot");
    CHECK(b.bench.probe.beginForAway() && b.bench.probe.pumpOnce(), "read for it");
    if(!b.nextPrinter({})) { return; }
    CHECK(b.source->readPass(b.outs())[0].empty(), "left out");
    CHECK(countOf(b.errors, "ended without writing") == 1 && b.resume.between, "the hole said");
    if(!b.nextSource({})) { return; }   // (the connection went)
    b.bench.probe.sendHeld();
    CHECK(b.source->readPass(b.outs())[0].empty(), "and the rest of that boot");
    CHECK(countOf(b.errors, "ended without writing") == 1, "the hole said once");
    CHECK(countOf(b.errors, "5 bytes of the log of that boot were left out") == 1, "the rest too");
    b.read = 62;   // (those 12 behind them)
    if(!b.nextSource("the second image")) { return; }
    CHECK(b.reads(40), "the boot that runs, whole");
}

// A hole that took the beginning of a boot of the place's own image: the strings fit, so the source that finds its bytes
// reads them on.
void transportOwnBootBeganInAHole() {
    using F = FlashedBench;
    F b{"holeown", {}};
    if(!beginsInAHole(b, F::first, "the first image")) { return; }
    CHECK(b.log(7) && b.bench.probe.pumpOnce(), "more of that boot");
    if(!b.nextPrinter("the first image")) { return; }
    CHECK(b.reads(7) && !b.source->reinitSeen(), "read on");
    CHECK(countOf(b.errors, "ended without writing") == 1 && b.errors.size() == 1,
          "the hole said, and nothing else");
    CHECK(b.log(5) && b.reads(5), "and on");
    CHECK(b.resume.epoch == b.memory.get32(F::epoch) && !b.resume.between,
          "the place stands in it");
}

// A hole that ends in front of a boot's beginning, the boot neither of the place's image nor the one that runs: its
// beginning says so, and nothing of it is decoded with the strings the source has.
void transportBootBehindAHole() {
    using F = FlashedBench;
    F b{"holeother", {}};
    if(!b.nextPrinter("the first image")) { return; }
    CHECK(b.reads(20), "its bytes");
    if(auto const written = b.source->handedOut()) {
        written({{}, {}}, uc_log::printer::WrittenLog{});
    }
    b.close();
    b.rtt.reinit(F::epoch, F::other);
    CHECK(b.log(30) && b.bench.probe.pumpOnce(), "a boot");
    b.bench.probe.forgetKept();   // (the place's boot and its end)
    CHECK(b.bench.probe.beginForAway() && b.bench.probe.pumpOnce(), "read for it");
    b.rtt.reinit(F::epoch, F::second);
    CHECK(b.log(40), "and another");
    static_cast<void>(b.bench.probe.pumpOnce());
    CHECK(b.bench.probe.beginForAway() && b.bench.probe.pumpOnce(), "read for it");
    b.errors.clear();
    if(!b.nextPrinter({})) { return; }
    CHECK(b.source->readPass(b.outs())[0].empty() && b.source->endedAtABoot(),
          "no byte of it with the place's strings");
    CHECK(countOf(b.errors, "ended without writing") == 1, "the hole said");
    for(int source = 0; source != 3; ++source) {
        if(!b.nextSource("the second image")) { return; }
        b.read         = 50;   // (what the boots in front of it logged)
        auto const got = b.source->readPass(b.outs())[0];
        if(got.empty()) {
            CHECK(b.source->endedAtABoot(), "nor with those of the image that runs");
            continue;
        }
        CHECK(b.got(got, 40), "the boot that runs, whole");
        CHECK(b.resume.epoch == b.memory.get32(F::epoch) && !b.resume.between,
              "the place stands in it");
        return;
    }
    CHECK(false, "the boot that runs is read");
}

// The same of an image without an RTT epoch: whose bytes stand behind the hole no block says, and none will - said, and
// the log goes on at a new place.
void transportHoleWithoutAnEpoch() {
    auto const dir = std::filesystem::temp_directory_path()
                   / fmt::format("uc_log_probe_unfenced_{}", ::getpid());
    for(bool const another : {false, true}) {   // a session began in the hole
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        PumpBench b;
        b.epochAt.reset();
        auto const open = [&] {
            CHECK(b.open() && b.source, "a source");
            if(!b.source) { return false; }
            b.source->begins({
              .logRings   = {0},
              .unfinished = {{}, {}},
              .strings    = "the image",
              .log        = uc_log::printer::WrittenLog{}
            });
            return true;
        };
        b.resume.keepIn(dir / "probe_place", "RP2350_M33_0");
        if(!open()) { return; }
        CHECK(b.log(20) && b.got(b.source->readPass(b.outs())[0], 20), "its bytes");
        if(auto const written = b.source->handedOut()) {
            written({{}, {}}, uc_log::printer::WrittenLog{});
        }
        b.close();
        CHECK(b.log(30) && b.bench.probe.pumpOnce(), "more, which the printer took along");
        if(another) {
            // (its end: an offset outside the ring, once)
            auto const at    = PumpBench::block + 24 + uc_log::printer::rtt_block::writeOffsetField;
            auto const stood = b.memory.get32(at);
            b.memory.put32(at, 1U << 30U);
            static_cast<void>(b.bench.probe.pumpOnce());
            b.memory.put32(at, stood);
            CHECK(b.bench.probe.beginForAway(), "and the next session's beginning");
        }
        b.bench.probe.forgetKept();
        CHECK(b.log(5) && b.bench.probe.pumpOnce(), "more behind it");
        b.resume = PumpResume{};
        b.resume.keepIn(dir / "probe_place", "RP2350_M33_0");
        b.errors.clear();
        b.read = 50;
        if(!open()) { return; }
        auto const got = b.source->readPass(b.outs())[0];
        CHECK(countOf(b.errors, "ended without writing") == 1, "the hole said");
        if(!another) {
            CHECK(b.got(got, 5) && b.errors.size() == 1, "the same session: read on");
            continue;
        }
        CHECK(got.empty() && b.source->endedAtABoot(), "another: nothing of it is handed out");
        CHECK(countOf(b.errors, "5 bytes of the log of that boot were left out") == 1
                && countOf(b.errors, "begins at a new place") == 1,
              "which is said");
        auto const said = b.errors.size();
        if(!open()) { return; }
        b.read = 55;
        CHECK(b.log(8) && b.got(b.source->readPass(b.outs())[0], 8) && b.errors.size() == said,
              "and the log goes on");
    }
    std::filesystem::remove_all(dir);
}

// Two holes in what a killed printer left - the source gets its journal's blocks from the keeper, then the probe's -:
// both are said. `drains`: the source that ends at the boot in its queue is drained, not read.
void twoHoles(bool drains) {
    using F = FlashedBench;
    F b{"twoholes", {F::second}};
    for(int source = 0; source != 2; ++source) {
        b.written = source == 0;
        if(source == 0 ? !b.nextPrinter({}) : !b.nextSource("the second image")) { return; }
        static_cast<void>(b.source->readPass(b.outs()));
        Clock::sleep_for(uc_log::probe::ProbeRtt<Transport>::acknowledgeEvery);
        static_cast<void>(b.source->readPass(b.outs()));
    }
    auto const all = [&] {
        b.newPrinter();
        auto killed = b.resume.keeper->recover(uc_log::printer::WrittenLog{});
        CHECK(killed.has_value(), "a journal");
        return killed ? std::move(*killed) : uc_log::probe::KilledPrinter{};
    }();
    CHECK(all.blocks.size() >= 4,
          "the old boot's rest, its end, the new one's beginning, its bytes");
    if(all.blocks.size() < 4) { return; }
    // the journal a full disk cut twice: in front of the new boot's beginning, and behind it
    auto rest = all.blocks;
    rest.erase(rest.begin(), rest.end() - 2);
    auto place = all.place;   // behind the old boot's rest
    place.had  = all.blocks.front().position;
    place.next = all.blocks.front().next();
    b.resume.keeper->replayed(std::move(place), std::move(rest));
    CHECK(b.log(10), "the boot logs on");
    static_cast<void>(b.bench.probe.pumpOnce());
    b.bench.probe.forgetKept();
    CHECK(b.log(8), "and on, with a pass between that the killed printer had");
    b.errors.clear();
    b.read = 20;
    if(!b.nextSource({})) { return; }
    auto const none = drains ? b.source->drain(b.outs()) : b.source->readPass(b.outs());
    CHECK(none[0].empty() && b.source->endedAtABoot()
            && countOf(b.errors, "ended without writing") == 1,
          "of the place's boot nothing is left, and that is said");
    CHECK(b.resume.between, "the place stands in front of the next");
    if(!b.nextSource("the second image")) { return; }
    CHECK(b.reads(30), "the bytes in front of the second hole");
    b.read = static_cast<std::uint8_t>(b.read + 10);
    CHECK(b.reads(8), "and those behind it");
    CHECK(b.source->takeHole(0), "the decoder told of it");
    CHECK(countOf(b.errors, "ended without writing") == 2 && b.errors.size() == 2, "both said");
    // what goes by from here on is this printer's own loss
    b.bench.probe.dropNextData = true;
    CHECK(b.log(9) && b.bench.probe.pumpOnce(), "the boot logs on");
    b.read = static_cast<std::uint8_t>(b.read + 9);
    CHECK(b.log(6) && b.reads(6), "and on");
    CHECK(countOf(b.errors, "ended without writing") == 2
            && countOf(b.errors, "9 bytes the probe read did not reach this printer") == 1,
          "no printer before it had those");
}

void transportTwoHoles() {
    for(bool const drains : {false, true}) { twoHoles(drains); }
}

// Flashed and back: the place's image is the one that runs, a boot of another between them. Its strings are not known.
void transportFlashedAndBack() {
    using F = FlashedBench;
    F b{
      "back",
      {F::other, F::first, F::first}
    };
    if(!b.nextPrinter("the first image")) { return; }
    CHECK(b.reads(20), "the rest of the boot the place stood in");
    if(!b.nextSource("the first image")) { return; }
    CHECK(b.source->readPass(b.outs())[0].empty() && countOf(b.errors, "it is left out") == 1,
          "the other image's boot: no byte of it, said");
    b.read = static_cast<std::uint8_t>(b.read + 30);
    for(std::size_t const bytes : {40U, 50U}) {
        if(!b.nextSource("the first image")) { return; }
        CHECK(b.reads(bytes), "the first image's boots");
    }
    CHECK(b.errors.size() == 1, "and nothing else to say");
}

// A printer killed inside a boot that went by without a line, of an image nobody had the strings of: the place's strings
// are another's still, and the boot's rest goes by as well - said -, with no catalog.
void transportKilledInAnUnknownBoot() {
    using F = FlashedBench;
    F b{
      "unknown",
      {F::second, F::second}
    };
    b.newPrinter();
    auto place = b.resume.keeper->takeFile();
    CHECK(place && *place, "the place the printer before left");
    if(!place || !*place) { return; }
    (*place)->image = uc_log::probe::BootImage{.epoch = 0, .build = F::other};
    b.resume.keeper->begin(**place, uc_log::printer::WrittenLog{});
    b.newPrinter();
    CHECK(!Transport::otherImage(b.resume, "the second image"), "not with the place's strings");
    if(!b.nextSource("the second image")) { return; }
    CHECK(!b.source->ofAnotherImage() && b.source->readPass(b.outs())[0].empty()
            && countOf(b.errors, "it is left out") == 1,
          "no byte of it, said");
    b.read = 20;
    for(std::size_t const bytes : {30U, 40U}) {
        if(!b.nextSource("the second image")) { return; }
        CHECK(b.reads(bytes), "the boots behind it");
    }
    CHECK(b.errors.size() == 1, "and nothing else to say");
}

// An image without an RTT epoch, so without boot words: the session that runs is known by its number alone, and its boot
// is the build's image (the printer flashed it: the place stands behind the boot before).
void transportNoBootWords() {
    PumpBench  b;
    auto const dir = std::filesystem::temp_directory_path()
                   / fmt::format("uc_log_probe_no_words_{}", ::getpid());
    std::filesystem::create_directories(dir);
    b.epochAt.reset();
    b.resume.keepIn(dir / "probe_place", "RP2350_M33_0");
    for(std::string const strings : {"the first image", "the second image"}) {
        CHECK(b.open(), "a source");
        if(!b.source) { return; }
        b.source->begins({
          .logRings   = {0},
          .unfinished = {{}, {}},
          .strings    = strings,
          .log        = uc_log::printer::WrittenLog{}
        });
        CHECK(b.log(20) && b.got(b.source->readPass(b.outs())[0], 20) && b.errors.empty(),
              "its bytes");
        b.source->stop();
        static_cast<void>(b.source->drain(b.outs()));
        b.close();
        Transport::bootReplaced(b.resume);
        CHECK(b.resume.between, "the place between two boots");
    }
    b.resume = PumpResume{};
    std::filesystem::remove_all(dir);
}

// An image without a build id: its boots' words are what an earlier boot left. Its boots behind the place are the running
// image's as long as the strings are the same; with other strings the boot the place stands in has its own, and no other
// boot is known.
void transportNoBuildId() {
    FlashedBench b{
      "noid",
      {std::nullopt, std::nullopt, std::nullopt}
    };
    if(!b.nextPrinter("the first image")) { return; }
    CHECK(b.reads(20), "the rest of the boot the place stood in");
    if(!b.nextSource("the first image")) { return; }
    std::array<std::byte, 5>                  part{};
    std::array<std::byte, 5>                  other{};
    std::array<std::span<std::byte>, 2> const outs{part, other};
    CHECK(b.got(b.source->readPass(outs)[0], 5), "the boot behind it, up to its fifth byte");
    if(!b.nextSource("the second image")) { return; }
    CHECK(b.source->ofAnotherImage(), "the build's files changed: not this boot's strings");
    if(!b.nextSource({})) { return; }
    CHECK(b.reads(25), "its rest with its own");
    if(!b.nextSource("the second image")) { return; }
    CHECK(b.source->readPass(b.outs())[0].empty() && countOf(b.errors, "it is left out") == 1,
          "the next one is nobody's: left out, said");
    b.read = static_cast<std::uint8_t>(b.read + 40);
    if(!b.nextSource("the second image")) { return; }
    CHECK(b.reads(50), "and the boot that runs");
}

// Two builds with the very same catalog, boots of both: every one of them can be decoded, whichever build runs.
void transportSameCatalog() {
    using F = FlashedBench;
    F b{
      "same",
      {F::first, F::second, F::second}
    };
    if(!b.nextPrinter("the first image")) { return; }
    CHECK(b.reads(20), "the rest of the boot the place stood in");
    for(std::size_t const bytes : {30U, 40U, 50U}) {
        if(!b.nextSource("the first image")) { return; }
        CHECK(!b.source->ofAnotherImage() && b.reads(bytes), "the boots behind it");
    }
    CHECK(b.errors.empty(), "nothing left out");
}

// A printer killed as it had received the beginning of another image's boot - or several boots, where it could not
// write its log: the blocks are in its journal, not at the probe any more. The next one's replay leaves them to the
// source, and every boot is read from its first byte.
void transportKilledAtAFlash() {
    using F = FlashedBench;
    for(bool const written : {true, false}) {
        F b{
          "killed",
          {F::second, F::second, F::second}
        };
        if(!b.nextPrinter({})) { return; }
        CHECK(b.reads(20) && b.source->endedAtABoot(), "a printer reads up to the boot");
        if(!written) {
            b.written = false;
            for(std::size_t const bytes : {30U, 40U}) {
                if(!b.nextSource("the second image")) { return; }
                CHECK(b.reads(bytes), "and on, its log file not written any more");
            }
            b.written = true;
        }
        b.newPrinter();   // it is killed
        std::size_t wrong{};
        Transport::replayKilled(
          b.resume,
          uc_log::printer::KilledLog{
            .entry    = [](std::size_t, std::string_view, auto const&) {},
            .writeAll = [] { return std::optional{uc_log::printer::WrittenLog{}}; },
            .strings =
              [](std::filesystem::path const&) {
                  return std::optional{uc_log::printer::LogStrings{}};
              },
            .wrong    = [](std::string_view, auto) {},   // (these bytes are no log's)
            .say      = [](std::string_view) {},
            .sayError = [&](std::string_view) { ++wrong; }});
        CHECK(wrong == 0, "nothing missing");
        b.read = 20;
        for(std::size_t const bytes : {30U, 40U, 50U}) {
            if(!b.nextSource("the second image")) { return; }
            CHECK(!b.source->ofAnotherImage() && b.reads(bytes), "every boot of the new image");
        }
        CHECK(b.errors.empty(), "no boot nobody saw, nothing lost");
    }
}

// Printers killed one behind the other while they catch up over the boots the probe read meanwhile - behind any number of
// steps: a source's begin, which takes blocks to find whose boot comes next, and each of its passes -, none of which
// wrote its log file: every boot's bytes reach the printer that lives, from the first one on, and none is said lost. The
// boots are of the image that runs (the source hands them out) or of the place's (its journal's are the replay's).
void transportKilledCatchingUp() {
    using F = FlashedBench;
    constexpr unsigned steps{8};
    for(auto const build : {F::second, F::first}) {
        for(unsigned kill = 0; kill != steps; ++kill) {
            F b{
              "catching",
              {build, build, build}
            };
            if(!b.nextPrinter({})) { return; }
            CHECK(b.reads(20) && b.source->endedAtABoot(), "a printer reads up to the first boot");
            auto behind = b.source->handedOut();
            CHECK(static_cast<bool>(behind), "its lines are written");
            if(behind) { behind({}, uc_log::printer::WrittenLog{}); }
            behind             = {};   // (it holds the keeper, and that the lock)
            auto const catalog = build == F::second ? "the second image" : "the first image";
            for(unsigned printers = 0; printers != 2; ++printers) {
                b.newPrinter();
                std::size_t bytes{};
                std::size_t wrong{};
                auto const  replay = [&] {
                    Transport::replayKilled(
                      b.resume,
                      uc_log::printer::KilledLog{
                        .entry    = [](std::size_t, std::string_view, auto const&) {},
                        .writeAll = [] { return std::optional{uc_log::printer::WrittenLog{}}; },
                        .strings =
                          [](std::filesystem::path const&) {
                              return std::optional{uc_log::printer::LogStrings{}};
                          },
                        .wrong = [](std::string_view, auto) {},   // (these bytes are no log's)
                        .say   = [](std::string_view) {},
                        .sayError =
                          [&](std::string_view m) {
                              ++wrong;
                              std::printf("    said: %s\n", std::string{m}.c_str());
                          }});
                };
                replay();
                auto const* const offered = b.resume.keeper->offered();
                CHECK(offered != nullptr, "the place");
                if(offered == nullptr) { return; }
                // (what the replay took: the bytes of the boots up to the one the place stands in now)
                auto const at = *offered;
                b.read        = 20;
                if(at.epoch != b.firstEpoch) {
                    for(std::uint32_t e = at.epoch, count = 30; e > b.firstEpoch + 2;
                        e -= 2, count += 10)
                    {
                        b.read = static_cast<std::uint8_t>(b.read + count);
                    }
                    b.read = static_cast<std::uint8_t>(b.read + at.handed.at(0));
                }
                CHECKF(wrong == 0, "killed behind %u steps: nothing missing in the journal", kill);
                b.written = printers == 1;   // the first one's log file takes nothing
                unsigned left{printers == 0 ? kill : 100};
                while(left != 0 && b.read != 140) {
                    if(!b.nextSource(catalog)) { return; }
                    --left;
                    for(; left != 0; --left) {
                        auto const passed = b.source->readPass(b.outs())[0];
                        bytes             = passed.size();
                        CHECK(b.got(passed, bytes), "the next bytes, in order");
                        if(b.source->endedAtABoot() || b.read == 140) { break; }
                    }
                }
                CHECK(printers == 0 || b.read == 140, "the last one: every byte of every boot");
            }
            CHECKF(b.errors.empty(),
                   "killed behind %u steps: nothing to say (%s)",
                   kill,
                   b.errors.empty() ? "" : b.errors.front().c_str());
        }
    }
}

// A printer that ends inside a record - its ring's last block one the pump cut (RttData::more) - and the next printer
// on its place: the record's head comes again, and its tail with the first pass of the pump's next session, which
// reads on in the same ring of the same boot. More is to come across that beginning; not across a boot.
void transportMoreAcrossSessions() {
    auto const dir = std::filesystem::temp_directory_path()
                   / ("uc_log_probe_more_" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    enum class Between : std::uint8_t { nothing, boot, unfenced };
    for(auto const between : {Between::nothing, Between::boot, Between::unfenced}) {
        bool const boot = between == Between::boot;
        auto const file = dir / ("place_" + std::to_string(static_cast<int>(between)));
        PumpBench  b;
        auto&      probe = b.bench.probe;
        if(between == Between::unfenced) { b.epochAt.reset(); }
        probe.passesAWork
          = 0;   // the pump's passes made here: a ring that holds more than one reads stays read in part
        b.resume.keepIn(file, "RP2350_M33_0");
        CHECK(b.open(), "a source, its place kept in a file");
        if(!b.source) { return; }
        CHECK(b.log(100) && probe.pumpOnce(), "100 bytes, a pass");
        auto passed = b.source->readPass(b.outs());
        CHECK(b.got(passed[0], 100) && !b.source->moreToCome(0),
              "a block up to the write offset: nothing more to come");
        CHECK(b.log(1500), "more than a pass reads of a ring");
        CHECK(probe.pumpOnce(), "a pass");
        passed = b.source->readPass(b.outs());
        CHECK(b.got(passed[0], 1024) && b.source->moreToCome(0),
              "the pass's 1024 bytes, cut: more of the ring is to come");
        // the last 30 bytes an unfinished record in the decoder; the printer ends its RTT - the target logs faster
        // than the close's drain reads, the ring stays inside the record - and goes
        probe.drainPasses = 0;
        auto written      = b.source->handedOut();
        CHECK(static_cast<bool>(written), "a snapshot of the place for the log file");
        std::vector<std::byte> head;
        for(std::uint8_t i = 30; i != 0; --i) {
            head.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(b.read - i)));
        }
        if(written) { written({{.bytes = head}, {}}, uc_log::printer::WrittenLog{}); }
        static_cast<void>(b.source->readPass(b.outs()));
        CHECK(std::filesystem::exists(file), "the place in the file");
        b.source->stop();
        auto const drained = b.source->drain(b.outs());
        CHECK(drained[0].empty(), "its drain: nothing read since");
        // the printer's end writes its log, and the place behind it (the close's blocks done with too)
        written = b.source->handedOut();
        CHECK(static_cast<bool>(written), "a last snapshot");
        if(written) { written({{.bytes = head}, {}}, uc_log::printer::WrittenLog{}); }
        written = {};   // (it holds the keeper, and that the lock)
        b.close();
        if(boot) { b.rtt.reinit(PumpBench::epoch); }
        b.resume = PumpResume{};
        b.resume.keepIn(file, "RP2350_M33_0");
        CHECK(b.open() && probe.rttResumes == 1,
              "the next printer comes back to the place in the file");
        if(!b.source) { return; }
        CHECK(!b.resume.carry.empty() && b.resume.carry[0].bytes == head,
              "the unfinished record's 30 bytes from the file, for the decoder");
        passed = b.source->readPass(b.outs());
        CHECK(passed[0].empty(), "and not again from the probe");
        if(boot) {
            CHECK(!b.source->moreToCome(0), "a boot since: the record's tail does not come");
            continue;
        }
        if(between == Between::unfenced) {
            CHECK(!b.source->moreToCome(0),
                  "an image without an epoch: a boot between the sessions would not be told - not "
                  "waited for");
            continue;
        }
        CHECK(b.source->moreToCome(0),
              "the pump's next session reads on in the same ring: the record's tail is to come");
        CHECK(probe.pumpOnce(), "a pass");
        passed = b.source->readPass(b.outs());
        CHECK(b.got(passed[0], 476) && !b.source->moreToCome(0),
              "the tail, up to the write offset: nothing more to come");
        CHECK(b.errors.empty(), "nothing to report");
    }
    std::filesystem::remove_all(dir);
}

// A source that ended at the beginning of a boot nobody saw, then closed for a reset the firmware announced: it took
// nothing behind that beginning, so its close did not end the session for the place - the place stands in the boot's
// session, with the bytes the probe read of it still to come. The next source hands those out, and ends at the next
// boot's beginning as at any boot nobody saw (taken as between two sessions at the close, it read on across it: two
// boots' bytes in one session).
void pumpEndedAtABoot() {
    PumpBench b;
    CHECK(b.open(), "a source");
    if(!b.source) { return; }
    CHECK(b.log(10), "the firmware logs");
    auto passed = b.source->readPass(b.outs());
    CHECK(b.got(passed[0], 10) && !b.source->endedAtABoot(), "read: the source runs");
    b.source->stop();
    static_cast<void>(b.source->drain(b.outs()));
    b.close();   // closed first: nobody reads the target, and nobody sees its next boot
    b.rtt.reinit(PumpBench::epoch);
    CHECK(b.log(5), "a boot, and what it logs");
    CHECK(b.open(), "back on the place: the pump's next session begins");
    if(!b.source) { return; }
    passed = b.source->readPass(b.outs());
    CHECK(passed[0].empty() && b.source->reinitSeen() && b.source->endedAtABoot(),
          "the source ends at the beginning of the boot nobody saw: nothing behind it is its");
    b.source->stopForReset(std::chrono::milliseconds{1500});
    auto const drained = b.source->drain(b.outs());
    CHECK(drained[0].empty(), "its close hands out nothing more");
    // mutation: the place between two sessions although the close's mark never came
    CHECK(!b.resume.between,
          "and does not end the boot's session for the place: its bytes are to come");
    b.close();
    b.rtt.reinit(PumpBench::epoch);
    CHECK(b.log(3), "the next boot, which nobody sees either");
    CHECK(b.open(), "back again");
    if(!b.source) { return; }
    passed = b.source->readPass(b.outs());
    CHECK(b.got(passed[0], 5), "the bytes of the boot the place stood in, and only those");
    CHECK(b.source->reinitSeen() && b.source->endedAtABoot(),
          "the source ends at the next boot's beginning: its bytes are the next source's");
    b.close();
    CHECK(b.open(), "the next source");
    if(!b.source) { return; }
    passed = b.source->readPass(b.outs());
    CHECK(b.got(passed[0], 3) && !b.source->reinitSeen(), "which reads that boot");
}

// The place across the printer's own reset or download (ProbeTransport::bootReplaced), and what a reset's pause
// leaves to take in front of one (placePaused).
void pumpAtThePrintersOwnReset() {
    {
        // behind the printer's own reset or download its next new place asks for the session from its beginning
        // (RttOpen::fromBeginning): passes the probe made for another client may have read the boot's first records
        PumpBench b;
        auto&     probe = b.bench.probe;
        CHECK(b.open() && !probe.lastRttOpen.fromBeginning, "a first source does not ask");
        if(!b.source) { return; }
        b.source->stop();   // the pump stops: another block may be opened
        b.close();
        Transport::forgetPlace(b.resume);   // the download's: no place to come back to
        Transport::bootReplaced(b.resume);
        CHECK(!b.open(PumpBench::block + 0x40) && probe.lastRttOpen.fromBeginning,
              "behind the printer's reset: asked, also where no block is found");
        CHECK(b.open() && probe.lastRttOpen.fromBeginning,
              "and asked again by the next try, which opens");
        b.close();
        CHECK(b.open() && !probe.lastRttOpen.fromBeginning, "once: the next source does not");
    }
    {
        // a source read up to its own close: the boot the printer starts next is the place's next session
        PumpBench b;
        CHECK(b.open(), "a source");
        if(!b.source) { return; }
        CHECK(b.log(10), "the firmware logs");
        auto passed = b.source->readPass(b.outs());
        CHECK(b.got(passed[0], 10), "read");
        b.source->stop();
        static_cast<void>(b.source->drain(b.outs()));
        b.close();
        CHECK(b.resume.closed && !b.resume.paused && !Transport::placePaused(b.resume),
              "ended at its close, for no pause: nothing is to be taken in front of a reset");
        Transport::bootReplaced(b.resume);
        b.rtt.reinit(PumpBench::epoch);   // the boot behind the printer's reset
        CHECK(b.log(5), "which logs");
        CHECK(b.open(), "back on the place");
        if(!b.source) { return; }
        passed = b.source->readPass(b.outs());
        CHECK(b.got(passed[0], 5) && !b.source->reinitSeen() && !b.source->endedAtABoot(),
              "the boot the printer started is read by the source that opens: no boot nobody saw");
    }
    {
        // a close whose rest the source did not take: the place still holds its session's last bytes
        PumpBench b;
        CHECK(b.open(), "a source");
        if(!b.source) { return; }
        CHECK(b.log(10), "the firmware logs");
        auto passed = b.source->readPass(b.outs());
        CHECK(b.got(passed[0], 10), "read");
        CHECK(b.log(4), "more, which the close's drain reads into the stream");
        b.source->stop();
        b.close();   // gone before it took them
        CHECK(!b.resume.closed, "not ended at its close");
        Transport::bootReplaced(b.resume);
        CHECK(!b.resume.between,
              "the place is not between two sessions: the old one's rest stands there");
        b.rtt.reinit(PumpBench::epoch);
        CHECK(b.log(3), "the boot behind the reset logs");
        CHECK(b.open(), "back on the place");
        if(!b.source) { return; }
        passed = b.source->readPass(b.outs());
        CHECK(b.got(passed[0], 4), "the old session's rest, and only that");
        CHECK(
          b.source->reinitSeen() && b.source->endedAtABoot(),
          "the source ends at the next session's beginning: two boots' bytes are two sessions'");
        b.close();
        CHECK(b.open(), "the next source");
        if(!b.source) { return; }
        passed = b.source->readPass(b.outs());
        CHECK(b.got(passed[0], 3) && !b.source->reinitSeen(), "which reads the boot");
    }
    {
        // closed for the pause of a reset the firmware announced
        PumpBench b;
        CHECK(b.open(), "a source");
        if(!b.source) { return; }
        CHECK(b.log(10), "the firmware logs");
        auto const passed = b.source->readPass(b.outs());
        CHECK(b.got(passed[0], 10), "read");
        b.source->stopForReset(std::chrono::milliseconds{1500});
        static_cast<void>(b.source->drain(b.outs()));
        b.close();
        CHECK(b.resume.paused && Transport::placePaused(b.resume),
              "the probe may read for the place from the pause's end: that is taken first");
        PumpResume placeless{b.resume};
        placeless.token = 0;
        CHECK(!Transport::placePaused(placeless), "no place: nothing to take");
        CHECK(b.open(), "the next source on the place");
        if(!b.source) { return; }
        b.source->stop();
        static_cast<void>(b.source->drain(b.outs()));
        b.close();
        CHECK(!b.resume.paused && !Transport::placePaused(b.resume),
              "a source since, closed for no pause: the pause is history");
    }

    // A second printer reads the same session of the pump: beside `b`, with a place of its own.
    struct Second {
        PumpResume                         resume{};
        std::vector<std::string>           said{};
        std::unique_ptr<Transport>         transport;
        std::unique_ptr<PumpBench::Source> source;
        std::array<std::byte, 4096>        big{};
        std::array<std::byte, 512>         small{};

        explicit Second(PumpBench& b) : transport{b.bench.connect()} {
            source = transport->openPump(
              PumpBench::block,
              3,
              PumpBench::epoch,
              PumpBench::announced,
              [this](std::uint32_t address, std::span<std::byte> out) {
                  transport->readMemory(address, out);
                  return true;
              },
              [this](std::string_view m) { said.emplace_back(m); },
              [this](std::string_view m) { said.emplace_back(m); },
              resume);
        }
    };

    {
        // another client read the session on across the printer's reset: the pump tells that session's end to the
        // printer's place too, in front of the beginning of the one its reset started
        PumpBench b;
        CHECK(b.open(), "a source");
        if(!b.source) { return; }
        CHECK(b.log(10), "the firmware logs");
        auto passed = b.source->readPass(b.outs());
        CHECK(b.got(passed[0], 10), "read");
        auto const before = b.source->sessionEpoch();
        Second     second{b};
        CHECK(second.source != nullptr, "a second printer reads the same session");
        if(!second.source) { return; }
        b.source->stop();
        static_cast<void>(b.source->drain(b.outs()));
        b.close();
        CHECK(b.resume.closed, "the first ended at its close");
        Transport::bootReplaced(b.resume);
        b.rtt.reinit(PumpBench::epoch);   // the boot behind the first printer's reset
        CHECK(b.log(5), "which logs");
        static_cast<void>(
          second.source->readPass(std::array<std::span<std::byte>, 2>{second.big, second.small}));
        CHECK(
          second.source->reinitSeen(),
          "the second's pass meets the boot: the session ends, told to every place that is kept");
        second.source.reset();
        second.transport.reset();
        CHECK(b.open(), "the first back on its place");
        if(!b.source) { return; }
        passed = b.source->readPass(b.outs());
        CHECK(passed[0].empty() && b.source->reinitSeen() && b.source->endedAtABoot(),
              "the source ends at the end the pump told its place: nothing behind it is its");
        // mutation: the open's epoch - the newest boot's - told as that of a session the source never began
        CHECK(!b.source->sessionEpoch().has_value() && !b.source->sessionBoots().has_value(),
              "in no session of its own: no epoch a reader would wait to see change");
        b.close();
        CHECK(b.open(), "the next source");
        if(!b.source) { return; }
        passed = b.source->readPass(b.outs());
        CHECK(b.got(passed[0], 5) && !b.source->reinitSeen(),
              "which reads the boot the printer started");
        CHECK(b.source->sessionEpoch().has_value() && b.source->sessionEpoch() != before,
              "in that boot's session");
    }
    {
        // ... and where that session goes on (its reset did not end it for the pump): the source that opens is in
        // it, with the epoch the open told - an end that comes then is that session's
        PumpBench b;
        CHECK(b.open(), "a source");
        if(!b.source) { return; }
        CHECK(b.log(10), "the firmware logs");
        auto passed = b.source->readPass(b.outs());
        CHECK(b.got(passed[0], 10), "read");
        auto const before = b.source->sessionEpoch();
        Second     second{b};
        CHECK(second.source != nullptr, "a second printer reads the same session");
        if(!second.source) { return; }
        b.source->stop();
        static_cast<void>(b.source->drain(b.outs()));
        b.close();
        Transport::bootReplaced(b.resume);
        CHECK(b.resume.between, "the place taken as between two sessions");
        CHECK(b.open(), "the first back, joining the session that still runs");
        if(!b.source) { return; }
        CHECK(b.log(4), "the firmware logs on");
        passed = b.source->readPass(b.outs());
        CHECK(b.got(passed[0], 4) && !b.source->reinitSeen(), "read: bytes of that session");
        CHECK(before.has_value() && b.source->sessionEpoch() == before,
              "whose epoch is the one a reader waits to see change");
    }
}

}   // namespace

int main(int    argc,
         char** argv) {
    uc_log::printer::VirtualTime const virtualTime;
    return uc_log::test::run(
      argc,
      argv,
      {
        {                           "hello",                            hello},
        {                    "notThisProbe",                     notThisProbe},
        {                        "requests",                         requests},
        {                        "refusals",                         refusals},
        {                         "inOrder",                          inOrder},
        {                            "dead",                             dead},
        {                          "stream",                           stream},
        {               "settingsAndReboot",                settingsAndReboot},
        {               "transportConnects",                transportConnects},
        {               "transportDebugKey",                transportDebugKey},
        {                          "search",                           search},
        {                  "transportPorts",                   transportPorts},
        {                 "transportMemory",                  transportMemory},
        {                   "transportCore",                    transportCore},
        {                 "transportResets",                  transportResets},
        {                   "transportPump",                    transportPump},
        {                      "profileSum",                       profileSum},
        {                "hostAndPortTexts",                 hostAndPortTexts},
        {                  "transportWaits",                   transportWaits},
        {               "transportProfiles",                transportProfiles},
        {   "transportProfilesBesideTheLog",    transportProfilesBesideTheLog},
        {                  "transportFlash",                   transportFlash},
        {                "flashedLineTimes",                 flashedLineTimes},
        {                      "hostSha256",                       hostSha256},
        {                 "flashPlansFirst",                  flashPlansFirst},
        {               "flashAheadBySlots",                flashAheadBySlots},
        {        "flashSkipsUnchangedUnits",         flashSkipsUnchangedUnits},
        {          "flashCorruptSoleSector",           flashCorruptSoleSector},
        {                "flashCorruptOnce",                 flashCorruptOnce},
        {                  "flashUnitAgain",                   flashUnitAgain},
        {             "flashFirstUnitAgain",              flashFirstUnitAgain},
        {    "flashFirstUnitAgainUnchanged",     flashFirstUnitAgainUnchanged},
        {               "flashCrcCollision",                flashCrcCollision},
        {                   "flashPatience",                    flashPatience},
        {              "flashWriteDeadline",               flashWriteDeadline},
        {            "flashEndWhilePending",             flashEndWhilePending},
        {                  "flashBeginBusy",                   flashBeginBusy},
        {                 "flashBeyondSize",                  flashBeyondSize},
        {                "flashEndedByLine",                 flashEndedByLine},
        {          "transportFlashRefusals",           transportFlashRefusals},
        {          "transportFlashFailures",           transportFlashFailures},
        {                  "flashExclusive",                   flashExclusive},
        {         "transportFlashOfAnother",          transportFlashOfAnother},
        {         "pumpWhileAnotherFlashes",          pumpWhileAnotherFlashes},
        {               "transportRamImage",                transportRamImage},
        {          "transportReadOfAnother",           transportReadOfAnother},
        {      "transportRamImageOfAnother",       transportRamImageOfAnother},
        {               "flashEndsAProfile",                flashEndsAProfile},
        {         "transportJoinsAtARecord",          transportJoinsAtARecord},
        {         "transportProbeRestarted",          transportProbeRestarted},
        { "transportRestartHandsEverything",  transportRestartHandsEverything},
        {           "transportPlaceInAFile",            transportPlaceInAFile},
        {  "transportAcknowledgedOnReceipt",   transportAcknowledgedOnReceipt},
        {          "transportKilledPrinter",           transportKilledPrinter},
        {            "transportHeldInReset",             transportHeldInReset},
        {         "transportJournalInFront",          transportJournalInFront},
        {          "transportImageReplaced",           transportImageReplaced},
        {       "transportBootBeganInAHole",        transportBootBeganInAHole},
        {          "transportLeftOutGoesOn",           transportLeftOutGoesOn},
        {    "transportOwnBootBeganInAHole",     transportOwnBootBeganInAHole},
        {        "transportBootBehindAHole",         transportBootBehindAHole},
        {     "transportHoleWithoutAnEpoch",      transportHoleWithoutAnEpoch},
        {               "transportTwoHoles",                transportTwoHoles},
        {         "transportFlashedBetween",          transportFlashedBetween},
        {         "transportFlashedAndBack",          transportFlashedAndBack},
        {  "transportKilledInAnUnknownBoot",   transportKilledInAnUnknownBoot},
        {            "transportNoBootWords",             transportNoBootWords},
        {              "transportNoBuildId",               transportNoBuildId},
        {            "transportSameCatalog",             transportSameCatalog},
        {         "transportKilledAtAFlash",          transportKilledAtAFlash},
        {           "transportBootReadLast",            transportBootReadLast},
        {       "transportKilledCatchingUp",        transportKilledCatchingUp},
        {   "transportAcknowledgementsLost",    transportAcknowledgementsLost},
        {               "transportPassEnds",                transportPassEnds},
        {              "transportPassTakes",               transportPassTakes},
        {        "transportPassTakesSoMuch",         transportPassTakesSoMuch},
        {     "transportRingsInStreamOrder",      transportRingsInStreamOrder},
        {"transportAcknowledgementsBatched", transportAcknowledgementsBatched},
        {            "transportPlaceStarts",             transportPlaceStarts},
        {     "transportMoreAcrossSessions",      transportMoreAcrossSessions},
        {                "pumpEndedAtABoot",                 pumpEndedAtABoot},
        {       "pumpAtThePrintersOwnReset",        pumpAtThePrintersOwnReset},
    });
}
