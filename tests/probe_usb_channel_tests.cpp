// uc_log/probe/UsbChannel.hpp - a Kvasir debug probe's two channels on USB - against a device that behaves as USB
// does (support/FakeUsbPort.hpp) in front of the fake probe (support/FakeProbe.hpp): the client's whole conversation
// in 64-byte packets, frames across many of them, transfers that a short or a zero-length packet ends or the time
// does, a read smaller than what came, a STALL as the probe's end of a session, a device that is unplugged and one
// that comes back, waits that end on the printer's clock, the session's Request::alive (also while no channel is
// used). How a probe is found among the devices (UsbFind.hpp). And the reader's transport on USB: the probe named by
// its serial number, both channels of one session, the probe list. No libusb: this builds and runs without it.
#include "support/Check.hpp"
#include "support/FakeProbe.hpp"
#include "support/FakeUsbPort.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/probe/Client.hpp"
#include "uc_log/probe/HostWire.hpp"
#include "uc_log/probe/ProbeTransport.hpp"
#include "uc_log/probe/Usb.hpp"
#include "uc_log/probe/UsbChannel.hpp"
#include "uc_log/probe/UsbFind.hpp"
#include "uc_log/probe/UsbPort.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mp-units/systems/si.h>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace uc_log::probe;
using namespace std::chrono_literals;
using uc_log::printer::Clock;
using uc_log_test_probe::FakeProbe;
using uc_log_test_probe::FakeUsbPort;
using W      = HostWire;
using Device = FakeUsbPort::Device;
namespace si = mp_units::si;

constexpr std::uint32_t ram = 0x2000'0000;

template<typename Exception,
         typename F>
bool throws(F&&              f,
            std::string_view saying = {}) {
    try {
        std::forward<F>(f)();
    } catch(Exception const& e) { return std::string_view{e.what()}.contains(saying); } catch(...) {
        return false;   // another exception than the one expected
    }
    return false;
}

struct Bench {
    FakeProbe               probe{};
    std::shared_ptr<Device> device = std::make_shared<Device>(probe);

    Bench() { probe.addRegion(ram, 0x4000); }

    UsbChannels channels() { return usbChannels(std::make_unique<FakeUsbPort>(device)); }
};

void session() {
    Bench bench;
    {
        auto   channels = bench.channels();
        Client client{std::move(channels.control), "usb test"};
        CHECK(bench.device->resets[0] == 1 && bench.device->resets[1] == 1
                && bench.device->opens == 1,
              "begun: both interfaces reset, then the open");
        CHECK(client.welcome().serial == bench.probe.serial && bench.probe.clients.size() == 1
                && bench.probe.clients[0] == "usb test",
              "preambles and the Hello across USB: the Welcome");
        CHECK(client.call(W::Status{}).sessions == 1, "a request and its answer");
        client.openStream(std::move(channels.stream));
        CHECK(!client.nextBlock(Clock::now() + 20ms).has_value(),
              "the stream channel is open, nothing told");
        bench.probe.tell(W::TargetEvent{.what = TargetChange::resetSeen});
        auto const told = client.nextBlock(Clock::now() + 20ms);
        CHECK(told && std::holds_alternative<W::TargetEvent>(told->body),
              "what the probe tells arrives on it");
        CHECK(bench.device->closes == 0, "the session lasts while a channel does");
    }
    CHECK(bench.device->closes == 1 && !bench.device->inSession(),
          "both channels gone: the session's close");
}

void packets() {
    Bench  bench;
    auto   channels = bench.channels();
    Client client{std::move(channels.control), "usb test"};
    client.call(W::Attach{.chip = Chip::rp2350, .core = 0, .speedCap = 1000 * si::kilo<si::hertz>});
    std::vector<std::byte> data(3000);
    for(std::size_t i = 0; i != data.size(); ++i) {
        data[i] = static_cast<std::byte>((i * 7U) & 0xFFU);
    }
    W::Access write{};
    write.ops.push_back(AccessOp{.kind = AccessKind::write, .address = ram, .size = 3000});
    write.data = data;
    client.call(write);
    CHECK(
      bench.device->largestOutPacket == FakeUsbPort::packet
        && bench.device->fullOutPackets >= 3000 / 64,
      "a frame of 3000 bytes goes out in 64-byte packets, the probe taking it a packet at a time");
    W::Access read{};
    read.ops.push_back(AccessOp{.kind = AccessKind::read, .address = ram, .size = 3000});
    auto const answer = client.call(read);
    CHECK(answer.data == data, "and comes back whole, read in packets");
    CHECK(std::ranges::all_of(bench.device->inTransferSizes,
                              [](std::size_t n) { return n <= UsbLink::readBytes; }),
          "no transfer larger than the host's buffer");
    auto const endedShort = std::ranges::count_if(bench.device->inTransferSizes,
                                                  [](std::size_t n) { return n % 64 != 0; });
    CHECK(bench.device->zeroLengthPackets != 0 || endedShort != 0,
          "transfers that a short or a zero-length packet ends");
}

void timedTransfers() {
    // a device that never ends a transfer by itself: the host's time does, and what came until then is handed out
    Bench bench;
    bench.device->endsTransfers = false;
    auto       channels         = bench.channels();
    auto const before           = Clock::now();
    Client     client{std::move(channels.control), "usb test"};
    CHECK(client.welcome().serial == bench.probe.serial,
          "the Welcome, out of transfers the time ended");
    CHECK(client.call(W::Status{}).sessions == 1, "and an answer");
    CHECK(Clock::now() - before < 1s, "each within a read's own wait");
}

void shortReads() {
    Bench bench;
    auto  channels = bench.channels();
    // the probe's preamble, 16 bytes, read 3 at a time into a span of no whole number of packets
    std::vector<std::byte>   got;
    std::array<std::byte, 3> piece{};
    while(got.size() < Preamble::size) {
        auto const n = channels.control->read(piece, Clock::now() + 10ms);
        if(n == 0) { break; }
        auto const came = std::span{piece}.first(n);
        got.insert(got.end(), came.begin(), came.end());
    }
    auto const preamble = Preamble::bytes(schemaHash);
    CHECK(got.size() == Preamble::size && std::ranges::equal(got, preamble),
          "a read smaller than what came: the rest waits for the next, nothing lost, no overflow");
    auto const before = Clock::now();
    CHECK(channels.control->read(piece, Clock::now()) == 0 && Clock::now() - before <= 1ms,
          "a read whose deadline is now looks once (1 ms at most) and says none");
    CHECK(bench.device->unboundedWaits == 0,
          "and asks the library for a time, not none (0: for ever)");
    auto const waited = Clock::now();
    CHECK(channels.control->read(piece, Clock::now() + 40ms) == 0 && Clock::now() - waited == 40ms,
          "nothing until a deadline: waited for on the clock, to the deadline");
}

void stall() {
    Bench  bench;
    auto   channels = bench.channels();
    Client client{std::move(channels.control), "usb test"};
    bench.device->stalled[0] = true;
    CHECK(throws<LinkError>([&] { client.call(W::Status{}); }, "the probe ended the session"),
          "a STALL is the probe's end of the session: LinkError");

    Bench  hub;
    auto   behind = hub.channels();
    Client lost{std::move(behind.control), "usb test"};
    hub.device->vanished = true;
    CHECK(throws<LinkError>([&] { lost.call(W::Status{}); }, "the probe is gone"),
          "a STALL from the hub in front of a probe that vanished is no end the probe told");
}

void probeEnds() {
    // the probe itself ends the connection (here: another schema's preamble): its endpoints stall
    {
        Bench bench;
        bench.probe.hash = schemaHash ^ 1U;
        CHECK(throws<LinkError>([&] { Client client{bench.channels().control, "usb test"}; }),
              "a probe of another schema: no client");
    }
    // what the probe wrote before it ended the session reaches the reader first, the end with the read after:
    // two full packets, then the halt, in one transfer
    Bench                      bench;
    auto                       channels = bench.channels();
    std::array<std::byte, 256> got{};
    CHECK(channels.control->read(got, Clock::now() + 50ms) == Preamble::size,
          "the probe's preamble");
    std::vector<std::byte> last(128);
    for(std::size_t i = 0; i != last.size(); ++i) { last[i] = static_cast<std::byte>(i); }
    bench.device->toHost[0].assign(last.begin(), last.end());
    bench.device->stalled[0] = true;
    auto const n             = channels.control->read(got, Clock::now() + 50ms);
    CHECK(n == last.size() && std::ranges::equal(std::span{got}.first(n), last),
          "the probe's last words are handed out");
    CHECK(throws<LinkError>(
            [&] { static_cast<void>(channels.control->read(got, Clock::now() + 50ms)); },
            "ended the session"),
          "then its end: LinkError");
}

void unplugAndBack() {
    Bench bench;
    {
        auto   channels = bench.channels();
        Client client{std::move(channels.control), "usb test"};
        bench.device->gone = true;
        CHECK(throws<LinkError>([&] { client.call(W::Status{}); }, "gone"),
              "the cable out: LinkError, the probe gone");
    }
    CHECK(throws<LinkError>([&] { static_cast<void>(bench.channels()); }, "gone"),
          "and no new session while it is out");
    bench.device->gone = false;   // in again
    auto   channels    = bench.channels();
    Client client{std::move(channels.control), "usb test"};
    CHECK(client.call(W::Status{}).sessions >= 1, "plugged in again: a new session works");
    CHECK(bench.device->opens == 2, "begun afresh");
}

void unplugMidFrame() {
    // the cable out after half of a frame went out: the write fails, and the next session begins clean
    Bench bench;
    {
        auto   channels = bench.channels();
        Client client{std::move(channels.control), "usb test"};
        bench.device->unplugAfter = 1000;
        W::Access write{};
        write.ops.push_back(AccessOp{.kind = AccessKind::write, .address = ram, .size = 3000});
        write.data.resize(3000);
        CHECK(throws<LinkError>([&] { client.call(write); }, "gone"),
              "the cable out mid-frame: LinkError");
    }
    bench.device->gone = false;   // in again
    auto   channels    = bench.channels();
    Client client{std::move(channels.control), "usb test"};
    CHECK(client.call(W::Status{}).sessions >= 1,
          "the next session works: the half frame reached nobody");
}

void stuckProbe() {
    // a probe that takes nothing more: the write gives up at the request's deadline, or after writeTimeout
    Bench bench;
    {
        auto   channels = bench.channels();
        Client client{std::move(channels.control), "usb test"};
        bench.device->nakOut = true;   // the probe takes nothing more ...
        W::Access write{};
        write.ops.push_back(AccessOp{.kind = AccessKind::write, .address = ram, .size = 100});
        write.data.resize(100);
        auto const before = Clock::now();
        CHECK(throws<LinkError>([&] { client.call(write); }, "took"),
              "a probe that takes nothing: the write gives up");
        CHECK(Clock::now() - before
                == std::min<Clock::duration>(UsbLink::writeTimeout, Client::defaultTimeout),
              "at the request's deadline or after writeTimeout, whichever comes first, on the "
              "printer's clock");
    }
    bench.device->nakOut = false;
    auto   channels      = bench.channels();
    Client client{std::move(channels.control), "usb test"};
    CHECK(client.call(W::Status{}).sessions >= 1, "the next session works");
    // a slow probe is not a stuck one: 3000 bytes at 1 s a packet take 47 s, longer than writeTimeout in all
    client.call(W::Attach{.chip = Chip::rp2350, .core = 0, .speedCap = 1000 * si::kilo<si::hertz>});
    bench.device->outPacketTime = 1s;
    W::Access write{};
    write.ops.push_back(AccessOp{.kind = AccessKind::write, .address = ram, .size = 3000});
    write.data.resize(3000);
    auto const before = Clock::now();
    bool       took   = true;
    try {
        client.call(write, 120s);
    } catch(std::exception const&) { took = false; }
    CHECK(took, "a probe that takes bytes, slowly: the write goes through");
    CHECK(Clock::now() - before > UsbLink::writeTimeout, "though it took longer than writeTimeout");
}

void silentProbe() {
    Bench  bench;
    auto   channels = bench.channels();
    Client client{std::move(channels.control), "usb test"};
    bench.probe.silent = true;
    auto const before  = Clock::now();
    CHECK(throws<LinkError>([&] { client.call(W::Status{}, 300ms); }), "no answer: LinkError");
    CHECK(Clock::now() - before == 300ms, "after the request's timeout, on the printer's clock");
}

void refusedOpen() {
    // the probe's firmware with no session free: it takes the open, sends nothing, and halts both interfaces after its
    // wait - the Client's first read, for the preamble, ends in that STALL
    Bench      bench;
    auto const before        = Clock::now();
    bench.device->refuseOpen = true;
    CHECK(throws<LinkError>([&] { Client client{bench.channels().control, "usb test"}; },
                            "the probe ended the session"),
          "a probe that has no session free: the open is taken, then a STALL - LinkError");
    CHECK(bench.device->opens == 1 && Clock::now() - before >= bench.device->refusedAfter,
          "after the probe's wait, not at the open");
    bench.device->refuseOpen = false;
    auto   channels          = bench.channels();
    Client client{std::move(channels.control), "usb test"};
    CHECK(client.call(W::Status{}).sessions >= 1, "a session free again: the next one works");
}

void alive() {
    // the session's Request::alive: never more than usb::aliveEvery apart while a channel is used, also through a
    // read that waits long for nothing and a write the probe takes slowly
    Bench bench;
    {
        auto   channels = bench.channels();
        Client client{std::move(channels.control), "usb test"};
        CHECK(client.call(W::Status{}).sessions == 1, "a session");
        std::array<std::byte, 64> got{};
        // the stream's preamble first: what is there now
        while(channels.stream->read(got, Clock::now()) != 0) {}
        bench.device->forgetUnheard();
        CHECK(channels.stream->read(got, Clock::now() + 5s) == 0,
              "a read of 5 s that gets nothing");
        CHECK(bench.device->alives >= 5 && bench.device->longestUnheard() <= usb::aliveEvery,
              "said alive throughout it");
        client.call(
          W::Attach{.chip = Chip::rp2350, .core = 0, .speedCap = 1000 * si::kilo<si::hertz>});
        bench.device->outPacketTime = 300ms;
        W::Access write{};
        write.ops.push_back(AccessOp{.kind = AccessKind::write, .address = ram, .size = 1000});
        write.data.resize(1000);
        auto const before = Clock::now();
        client.call(write, 60s);
        CHECK(Clock::now() - before > 4s && bench.device->longestUnheard() <= usb::aliveEvery,
              "and through a write of several seconds");
    }
    CHECK(bench.device->longestUnheard() <= usb::aliveEvery, "to the session's end");
}

void aliveWhileIdle() {
    // a reader that holds the transport and makes no transfer on either channel for longer than the probe's
    // usb::aliveLost (a reader busy elsewhere): the session's own thread says alive all the same
    Bench bench;
    int   alivesAtEnd{};
    {
        auto channels = bench.channels();
        Clock::sleep_for(3 * usb::aliveLost);
        CHECK(bench.device->inTransfers == 0 && bench.device->outTransfers == 0,
              "no transfer in all that time");
        CHECK(bench.device->alives >= 29, "Request::alive every usb::aliveEvery");
    }
    // counted behind the close: the session's thread may say alive once more between a look inside the scope and
    // the close (seen 1 run in 3-20 on a loaded host)
    alivesAtEnd = bench.device->alives;
    CHECK(bench.device->longestUnheard() <= usb::aliveEvery,
          "never more than usb::aliveEvery apart, from the open to the close");
    Clock::sleep_for(5 * usb::aliveEvery);
    CHECK(bench.device->alives == alivesAtEnd && bench.device->closes == 1,
          "none after the session's end");
}

void finding() {
    using usb::Candidate;
    using usb::InterfaceSeen;
    // which device is a probe: the ids, and interface 0 of the vendor class with the control channel's protocol byte
    std::array const probeInterfaces{
      InterfaceSeen{.number = 0, .interfaceClass = 0xFF, .protocol = usb::controlProtocol},
      InterfaceSeen{.number = 1, .interfaceClass = 0xFF,  .protocol = usb::streamProtocol}
    };
    CHECK(usb::isProbe(usb::vendorId, usb::productId, probeInterfaces), "the probe's device");
    CHECK(
      !usb::isProbe(usb::vendorId, static_cast<std::uint16_t>(usb::productId + 1U), probeInterfaces)
        && !usb::isProbe(static_cast<std::uint16_t>(usb::vendorId + 1U),
                         usb::productId,
                         probeInterfaces),
      "not with other ids");
    std::array const streamFirst{
      InterfaceSeen{.number = 0, .interfaceClass = 0xFF,  .protocol = usb::streamProtocol},
      InterfaceSeen{.number = 1, .interfaceClass = 0xFF, .protocol = usb::controlProtocol}
    };
    CHECK(!usb::isProbe(usb::vendorId, usb::productId, streamFirst),
          "not where interface 0 has the stream's protocol byte");
    std::array const otherClass{
      InterfaceSeen{.number = 0, .interfaceClass = 0x0A, .protocol = usb::controlProtocol}
    };
    CHECK(!usb::isProbe(usb::vendorId, usb::productId, otherClass), "nor another class");
    CHECK(!usb::isProbe(usb::vendorId, usb::productId, {}), "nor without interfaces");

    // the serial number string read back
    CHECK(usb::serialOfString("00C0FFEE") == 0x00C0'FFEEU && !usb::serialOfString("1").has_value()
            && !usb::serialOfString(std::nullopt).has_value(),
          "the serial from its string; none from another device's or an unread one");

    // which one is taken
    std::vector<Candidate> const two{
      Candidate{.serial  = 0x00C0'FFEE,
                .product = "Kvasir probe",
                .where   = "bus 1 port 2",
                .unread  = {}},
      Candidate{.serial  = 0x1234'5678,
                .product = "Kvasir probe",
                .where   = "bus 1 port 3",
                .unread  = {}}
    };
    CHECK(usb::choose(two, 0x1234'5678U) == 1 && usb::choose(two, 0x00C0'FFEEU) == 0,
          "the one the serial names");
    CHECK(throws<std::runtime_error>(
            [&] { static_cast<void>(usb::choose(two, std::nullopt)); },
            "2 Kvasir probes on USB: name one with --usb_probe: 00C0FFEE (bus 1 port 2) 12345678 "
            "(bus 1 port 3)"),
          "two and none named: refused, naming both");
    CHECK(throws<std::runtime_error>(
            [&] { static_cast<void>(usb::choose(two, 0x0000'0001U)); },
            "no Kvasir probe 00000001 on USB; 00C0FFEE at bus 1 port 2; 12345678 at bus 1 port 3"),
          "a serial that is none of them: refused, saying which there are");
    std::vector<Candidate> const one{
      Candidate{.serial  = std::nullopt,
                .product = {},
                .where   = "bus 2 port 1",
                .unread  = "Access denied"}
    };
    CHECK(usb::choose(one, std::nullopt) == 0, "the only one, its serial unread");
    CHECK(throws<std::runtime_error>([&] { static_cast<void>(usb::choose(one, 0x00C0'FFEEU)); },
                                     "(serial unread: Access denied) at bus 2 port 1"),
          "but not as the one a serial names");
    CHECK(throws<std::runtime_error>([] { static_cast<void>(usb::choose({}, std::nullopt)); },
                                     "no Kvasir probe on USB"),
          "none there");
    CHECK(usb::openRefusal(one[0], true, "Access denied")
              == "the Kvasir probe at bus 2 port 1: no permission to open it (a udev rule for "
                 "2e8a:0009)"
            && usb::openRefusal(one[0], false, "Resource busy")
                 == "the Kvasir probe at bus 2 port 1: Resource busy",
          "a probe that does not open: why");
    CHECK(usb::heldText("the Kvasir probe 00C0FFEE")
            == "the Kvasir probe 00C0FFEE: another program has it open on USB (another printer?). If it is on the "
               "network too: --host ADDRESS",
          "a probe another program holds: the way beside it");
}

// ---- the transport on USB
struct UsbConnector {
    static inline Bench*       bench = nullptr;
    static inline std::string* asked
      = nullptr;   // the probe the transport asked for, into the case's
    static inline int tcp{};

    static std::unique_ptr<Channel> control(std::string const& /*host*/,
                                            std::uint16_t /*port*/) {
        ++tcp;
        return bench->probe.control();
    }

    static std::unique_ptr<Channel> stream(std::string const& /*host*/,
                                           std::uint16_t /*port*/) {
        ++tcp;
        return bench->probe.stream();
    }

    static UsbChannels usb(std::string const& probe) {
        *asked = probe;
        return bench->channels();
    }

    static std::vector<UsbProbeInfo> usbProbes() {
        return {
          UsbProbeInfo{.serial = 0x00C0'FFEE, .product = "Kvasir probe", .where = "bus 1 port 2"}
        };
    }
};

using Transport = BasicProbeTransport<UsbConnector>;

// the connector's view of the case's bench, for as long as the case runs
struct UsbBench {
    Bench       bench{};
    std::string asked{};

    UsbBench() {
        UsbConnector::bench = &bench;
        UsbConnector::asked = &asked;
        UsbConnector::tcp   = 0;
    }

    UsbBench(UsbBench const&)            = delete;
    UsbBench& operator=(UsbBench const&) = delete;

    ~UsbBench() {
        UsbConnector::bench = nullptr;
        UsbConnector::asked = nullptr;
    }
};

void transport() {
    UsbBench    usbBench;
    auto&       bench = usbBench.bench;
    auto const& asked = usbBench.asked;
    for(std::uint32_t i = 0; i != 0x100; i += 4) { bench.probe.setWord(ram + i, 0xAB00'0000U + i); }
    {
        std::vector<std::string>    said;
        Transport::Connection const onUsb{.probe = "00c0ffee", .onUsb = true};
        Transport                   t{"RP2350_M33_0",
                                      4000,
                                      onUsb,
                                      [&](std::string_view m) { said.emplace_back(m); },
                                      [](std::string_view) {}};
        CHECK(asked == "00c0ffee" && UsbConnector::tcp == 0,
              "on USB: the probe there that --usb_probe names, and no TCP");
        CHECK(bench.probe.attaches == 1 && said.size() == 1, "attached, and said so");
        std::vector<std::byte> bytes(8);
        t.readMemory(ram + 8, bytes);
        CHECK(bytes[0] == std::byte{0x08} && bytes[3] == std::byte{0xAB}, "memory read through it");
        t.profileStart(0, 100ms);
        CHECK(UsbConnector::tcp == 0, "the stream channel is the USB session's");
        CHECK(bench.device->opens == 1, "one session for both channels");
    }
    CHECK(bench.device->closes == 1, "and closed with the transport");
    {
        Transport t{"RP2350_M33_0",
                    4000,
                    Transport::Connection{.host = "192.0.2.7"},
                    [](std::string_view) {},
                    [](std::string_view) {}};
        CHECK(UsbConnector::tcp == 1 && bench.device->opens == 1, "with a host: TCP, not USB");
    }
    // neither a host nor USB: the probe a search finds - a connector without a search finds none - never one on USB
    CHECK(throws<LinkError>(
            [] {
                Transport const t{"RP2350_M33_0",
                                  4000,
                                  Transport::Connection{.probe = "00c0ffee"},
                                  [](std::string_view) {},
                                  [](std::string_view) {}};
            },
            "no Kvasir probe answered on the network"),
          "no host and not on USB: a search, not the probe on USB");
    CHECK(asked == "00c0ffee" && bench.device->opens == 1 && UsbConnector::tcp == 1,
          "and neither USB nor TCP asked for it");
    auto const listed = Transport::listProbes();
    CHECK(listed.size() == 1 && listed[0].serialNumber == 0x00C0'FFEE && listed[0].onUsb
            && listed[0].nickName == "bus 1 port 2",
          "the probe list: the probes on USB");
    CHECK(
      throws<LinkError>([] { static_cast<void>(openUsb("12345")); }, "eight hexadecimal digits"),
      "--probe that is no serial number: said what one is");
}

}   // namespace

int main(int    argc,
         char** argv) {
    uc_log::printer::VirtualTime const virtualTime;
    return uc_log::test::run(argc,
                             argv,
                             {
                               {       "session",        session},
                               {       "packets",        packets},
                               {"timedTransfers", timedTransfers},
                               {    "shortReads",     shortReads},
                               {         "stall",          stall},
                               {     "probeEnds",      probeEnds},
                               { "unplugAndBack",  unplugAndBack},
                               {"unplugMidFrame", unplugMidFrame},
                               {    "stuckProbe",     stuckProbe},
                               {   "silentProbe",    silentProbe},
                               {   "refusedOpen",    refusedOpen},
                               {         "alive",          alive},
                               {"aliveWhileIdle", aliveWhileIdle},
                               {       "finding",        finding},
                               {     "transport",      transport},
    });
}
