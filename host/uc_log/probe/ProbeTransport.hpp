#pragma once
// The printer's reader on a Kvasir debug probe: the calls the reader makes on its transport - the ones jlink/JLink.hpp
// has for a J-Link - each as requests to the probe (uc_log/probe/Client.hpp). One transport is one connection: built,
// it has said hello and attached the target; a failure of the connection kills it (every later call throws), and the
// reader builds the next.
//
// RTT: the probe reads the target's rings itself and tells their bytes on the connection's stream channel - openPump()
// gives the reader that as its source (uc_log/probe/ProbeRtt.hpp), one a connection; what carries the log from one
// connection to the next is the PumpResume the reader keeps. There is no RTT a host polls (startRtt, rttRead,
// rttWrite, readStatus); the reader's own reading through readMemory works on a probe as on any transport.
//
// What the probe does by itself beside RTT, and the reader asks for as its ops (uc_log/printer/TargetOp.hpp): a wait
// for a value - the probe looks with every pass of its loop, where the printer would read once a round trip - and a
// profile, the program counter sampled as fast as the probe's wires go and told on the stream channel. The stream is
// read by the RTT source while there is one, by profilePoll() otherwise; a profile ends with its connection.
//
// Flashing: the probe plans, stages, writes and verifies the image by units (FlashBegin to FlashEnd; the flow in
// uc_log/probe/ProbeFlash.hpp); a RAM image is written by memory accesses and started by hand, as a J-Link's is.
// While another client of the probe flashes, the probe keeps the target for it and refuses it to this one (busy): a
// request about the target waits for it to be free - othersFlashMost at most for every request asked meanwhile
// together - and a target in another's hands is neither silent nor gone.
//
// Which probe: the one at --host (TCP); the one on USB (Connection::onUsb, UsbChannel.hpp) - the one there is, or the
// one Connection::probe names by its serial number; or, with neither, the one a search on the network finds
// (uc_log/probe/Finder.hpp) that --probe names, by its name or serial number, or the only one that answers.
// listProbes() is that search, and the probes on USB.
//
// What a probe does not have: a script file. A chip locked by a debug key is opened by the key itself, from the file
// Connection::debugKeyFile names (uc_log/probe/DebugKeyText.hpp), read at every connection and handed to the probe with
// the Attach.
#include "jlink/JLink.hpp"   // JLink::MemoryWrite, JLink::RamImageStart: the reader's types for both
#include "uc_log/printer/CortexM.hpp"
#include "uc_log/printer/KilledLog.hpp"
#include "uc_log/printer/Le32.hpp"
#include "uc_log/printer/ProbeInUse.hpp"
#include "uc_log/printer/Profile.hpp"
#include "uc_log/printer/RttSource.hpp"
#include "uc_log/printer/TargetOp.hpp"
#include "uc_log/probe/Client.hpp"
#include "uc_log/probe/DebugKeyText.hpp"
#include "uc_log/probe/Finder.hpp"
#include "uc_log/probe/Freeings.hpp"
#include "uc_log/probe/HostAndPort.hpp"
#include "uc_log/probe/ProbeFlash.hpp"
#include "uc_log/probe/ProbeRtt.hpp"
#include "uc_log/probe/ProfileSum.hpp"
#include "uc_log/probe/Replay.hpp"
#include "uc_log/probe/UsbChannel.hpp"
#include "uc_log/probe/UsbPort.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fmt/format.h>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mp-units/systems/si.h>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uc_log::probe {

/// How a transport reaches its probe: over TCP at an address, found by a search on the network (datagrams(),
/// searchAt()), or on USB (usb(), usbProbes()). A connector without some of them (a test's) reaches no probe that way.
struct TcpConnector {
    static constexpr std::chrono::milliseconds connectTimeout{3000};

    static std::unique_ptr<Channel> control(std::string const& host,
                                            std::uint16_t      port) {
        if(host.empty()) {
            throw LinkError{"a Kvasir probe on the network is reached by its address: give --host"};
        }
        return std::make_unique<TcpChannel>(host, port, connectTimeout);
    }

    /// The stream channel of the connection `control()` made to `host`.
    static std::unique_ptr<Channel> stream(std::string const& host,
                                           std::uint16_t      port) {
        return std::make_unique<TcpChannel>(host, port, connectTimeout);
    }

    /// A search for probes: from a UDP socket of this machine, to slook's group, which every probe joins.
    static std::unique_ptr<DatagramPort> datagrams() { return std::make_unique<UdpDatagrams>(); }

    static std::vector<AskAt> searchAt() { return {AskAt{}}; }

    /// Both channels of a session with the probe on USB that `probe` names (its serial number; empty: the one there is).
    static UsbChannels usb(std::string const& probe) { return openUsb(probe); }

    static std::vector<UsbProbeInfo> usbProbes() {
        return usbBuiltIn() ? listUsbProbes() : std::vector<UsbProbeInfo>{};
    }
};

/// The chip and core a J-Link device name means to a probe ("RP2350_M33_0", "RP2350_M33_1"); nullopt: none it knows.
struct TargetChoice {
    Chip         chip{};
    std::uint8_t core{};
};

constexpr std::optional<TargetChoice> targetOf(std::string_view device) {
    if(!device.starts_with("RP2350")) { return std::nullopt; }
    return TargetChoice{.chip = Chip::rp2350,
                        .core = static_cast<std::uint8_t>(device.ends_with("_1") ? 1 : 0)};
}

template<typename Connector>
class BasicProbeTransport {
public:
    using W     = HostWire;
    using Clock = uc_log::printer::Clock;

    /// The RTT link's state as the reader keeps it (its own RTT reading fills it).
    struct Status {
        std::uint32_t numBytesTransferred{};
        std::uint32_t numBytesRead{};
        int           hostOverflowCount{};
        int           isRunning{};
        int           numUpBuffers{};
        int           numDownBuffers{};
        std::uint32_t overflowMask{};
    };

    struct BufferDesc {
        std::uint32_t index{};
        bool          isDown{};
        std::string   name;
        std::uint32_t size{};
        std::uint32_t flags{};
    };

    struct Connection {
        /// The probe's address or name - or `address:port`: its control port, the stream port the one above it (a
        /// probe listens on such a pair; the simulated one on any). Empty: the probe a search finds (`probe`).
        std::string   host{};
        std::uint16_t port{controlPort};
        std::uint16_t streamPort{uc_log::probe::streamPort};
        /// Without a host: the probe's name or serial number (names() in uc_log/probe/Finder.hpp), or on USB its
        /// serial number (eight hexadecimal digits); empty: the only one that answers, or the one on USB.
        std::string probe{};
        std::string scriptFile{};   // unused: a probe runs no script
        std::string
          debugKeyFile{};   // the chip's debug key (uc_log/probe/DebugKeyText.hpp); empty: none
        /// The probe is on USB (UsbChannel.hpp), named by `probe`; `host` means nothing then.
        bool onUsb{};
        /// The reader's: a request that waits while another client of the probe flashes the target gives up when a
        /// stop is requested, refused as it was (busy).
        std::stop_token stop{};
        /// The reader's, kept across its connections: the probe's freeings of a stuck target this printer has
        /// heard of, and what it has said of the probe itself (its restarts, its health) - each connection's Welcome is
        /// handed to it before the target is attached (an attach that fails on a stuck target ends the connection).
        /// nullptr: nobody keeps them, and the probe's health is not asked.
        uc_log::probe::Freeings* freeings{};
        /// The probe does not reset the target by itself when its bus is stuck (Wire.hpp, Attach::leaveStuck).
        bool leaveStuck{};
        /// Who this client says it is (Hello): what the probe's page and its other clients' messages name it by.
        std::string client{"uc_log_printer"};
    };

    struct Probe {
        std::uint32_t serialNumber{};
        std::string   product{};
        std::string   nickName{};
        bool          onUsb{};
        bool          kvasir{true};
    };

    /// What the reader keeps from one connection to the next for openPump().
    using PumpResume = uc_log::probe::PumpResume;
    /// ... and of the probe's freeings of a stuck target (Connection::freeings).
    using Freeings = uc_log::probe::Freeings;

    /// DCRSR.REGSEL, as the reader names the ones it uses.
    enum class CoreRegister : int { sp = 13, lr = 14, pc = 15, xpsr = 16, msp = 17, psp = 18 };

    /// How the printer's messages name this transport ("start Kvasir probe", "stopped Kvasir probe").
    static constexpr std::string_view toolName{"Kvasir probe"};

    /// How long a search waits for the probes' answers.
    static constexpr std::chrono::milliseconds searchWait{1000};

    /// The probes a search on the network finds - their serial number, their name as the nickname, and where they are
    /// and whether they speak this program's protocol as the product - and the probes on USB (listUsb). Nothing of
    /// either for a connector without it. No J-Link: those are the other transport's to list.
    static std::vector<Probe> listProbes() {
        auto out = listFound();
        out.append_range(listUsb());
        return out;
    }

    /// Those a search on the network finds, after searchWait.
    static std::vector<Probe> listFound() {
        std::vector<Probe> out;
        for(auto const& found : search()) {
            out.push_back(
              Probe{.serialNumber = found.info ? found.info->serial : 0,
                    .product      = fmt::format("Kvasir probe at {}{}",
                                                found.address,
                                                found.otherSchema() ? ", another protocol" : ""),
                    .nickName     = found.name,
                    .onUsb        = false,
                    .kvasir       = true});
        }
        return out;
    }

    /// Those on USB: onUsb, and where on the bus as the nickname.
    static std::vector<Probe> listUsb() {
        std::vector<Probe> out;
        if constexpr(requires { Connector::usbProbes(); }) {
            for(auto const& p : Connector::usbProbes()) {
                out.push_back(Probe{.serialNumber = p.serial,
                                    .product      = p.product,
                                    .nickName     = p.where,
                                    .onUsb        = true,
                                    .kvasir       = true});
            }
        }
        return out;
    }

    /// The probes a search on the network finds, as they answered (their address, ports, sessions, build, schema):
    /// with the connector's datagrams, at its places, for searchWait (findProbes: a name may name two probes).
    /// `more`: asked too - a probe no question to the group reaches (beyond a router). Nothing without a search.
    static std::vector<FoundProbe> search(std::span<AskAt const> more = {}) {
        if constexpr(requires {
                         Connector::datagrams();
                         Connector::searchAt();
                     })
        {
            auto const port  = Connector::datagrams();
            auto       askAt = Connector::searchAt();
            askAt.insert(askAt.end(), more.begin(), more.end());
            return findProbes(*port, askAt, searchWait);
        } else {
            return {};
        }
    }

    /// A client of the probe `connection` names that has said hello and attached no target: for what is asked of
    /// the probe alone (its Status). Found and reached as a transport's probe is; throws as its constructor does.
    static Client connectProbe(Connection const& connection) {
        auto const endpoint = reach(connection);
        // a session on USB has both channels: this one is not read
        std::unique_ptr<Channel> usbStream;
        return hello(openControl(endpoint, usbStream), endpoint, connection.client);
    }

    /// `speed`: the most SWCLK may have, in kHz. `device`: the J-Link device name the chip package gives.
    template<typename MessageF,
             typename ErrorF>
    BasicProbeTransport(std::string const& device,
                        std::uint32_t      speed,
                        Connection const&  connection,
                        MessageF&&         message,
                        ErrorF&&           error)
      : endpoint_{reach(connection)}
      , client_{hello(openControl(endpoint_,
                                  usbStream_),
                      endpoint_,
                      connection.client)}
      , say_{std::forward<MessageF>(message)}
      , sayError_{std::forward<ErrorF>(error)}
      , stop_{connection.stop}
      , freeings_{connection.freeings} {
        namespace si      = mp_units::si;
        auto const target = targetOf(device);
        if(!target) {
            throw std::runtime_error{
              fmt::format("a Kvasir probe knows no chip for the device name '{}' (RP2350 only)",
                          device)};
        }
        core_ = target->core;
        if(connection.freeings != nullptr) { connection.freeings->welcome(client_.welcome()); }
        auto const key      = debugKeyOf(connection.debugKeyFile);
        auto const attached = askTarget(W::Attach{.chip       = target->chip,
                                                  .core       = target->core,
                                                  .speedCap   = speed * si::kilo<si::hertz>,
                                                  .debugKey   = key,
                                                  .leaveStuck = connection.leaveStuck},
                                        attachTimeout);
        speed_              = attached.speed;
        say_(fmt::format("Kvasir probe {:08X} ({}): DPIDR {:#010x}, CPUID {:#010x}, SWCLK {} kHz{}",
                         client_.welcome().serial,
                         client_.welcome().build,
                         attached.dpidr,
                         attached.cpuid,
                         attached.speed.numerical_value_in(si::kilo<si::hertz>),
                         key ? ", debug key entered" : ""));
    }

    BasicProbeTransport(BasicProbeTransport const&)            = delete;
    BasicProbeTransport& operator=(BasicProbeTransport const&) = delete;

    /// The place `resume` names in the probe's stream (an earlier connection's RttOpened::token) closed for good: the
    /// probe does not read for it after the pause of a reset it closed for, nor on (RttClose::place) - its printer is
    /// alive and flashes or resets the target first, or stops. Nothing where it names none, or one of a run of the
    /// probe that is over.
    void closePlace(PumpResume const& resume) {
        if(resume.token == 0 || resume.run != client_.welcome().run) { return; }
        static_cast<void>(client_.call(W::RttClose{.resetPause = {}, .place = resume.token}));
    }

    /// A reset of the whole chip on a connection of its own that attaches no target (Wire.hpp Reset: every kind but
    /// `system` needs no Attach, and a flashing that runs ends for it): the lever on a target no attach gets through to
    /// - a bus that refuses every access, a debug port that does not come up. `low`: how long the line is held, for
    /// ResetKind::line.
    static void resetChip(Connection const&         connection,
                          ResetKind                 kind,
                          std::chrono::milliseconds low = {}) {
        BasicProbeTransport transport{connection, PlaceOnly{}};
        static_cast<void>(
          transport.client_.call(W::Reset{.kind         = kind,
                                          .haltAtVector = false,
                                          .low          = std::chrono::duration_cast<Millis>(low),
                                          .before       = {}},
                                 resetTimeout));
    }

    /// The same on a connection of its own that attaches no target: for a printer that stops in a reset's pause.
    static void closePlace(Connection const& connection,
                           PumpResume const& resume) {
        if(resume.token == 0) { return; }
        BasicProbeTransport{connection, PlaceOnly{}}.closePlace(resume);
    }

    /// Whether the place `resume` names was closed for the pause of a reset the firmware announced, and no source
    /// has opened it since: the probe reads for it from the pause's end (RttClose::resetPause), and what it read
    /// there is the printer's to take - by a source that reads the place up - before it replaces the boot itself.
    [[nodiscard]] static bool placePaused(PumpResume const& resume) {
        return resume.paused && resume.token != 0;
    }

    /// The printer replaced the boot itself (its reset, the one behind its download too). Where the source before had
    /// closed the place with nothing of it on the way, the session the place stood in is over with that: what stands
    /// there next is the beginning of the session of the boot the printer started - its own, not a boot nobody saw.
    /// (A place not read up to its close still holds its session's last bytes: that session's end is in the stream
    /// behind them. Where the pump still ran the session - another client read it, or it was kept for one away - it
    /// tells its end to this place too, in front of the next beginning: the source that opens ends there, in no
    /// session of its own, and the next one begins the boot's - ProbeRtt.)
    static void bootReplaced(PumpResume& resume) {
        if(resume.closed) { resume.between = true; }
        // where the next source opens a new place, it begins at the session's beginning: passes the probe made for
        // another client meanwhile read the boot's first records (RttOpen::fromBeginning)
        resume.replaced = true;
    }

    /// The place `resume` names is no place of its printer's any more (BasicRttReader::forgetPlace): what the place file
    /// held is removed and not taken, the next source opens a new place. The probe's place is left to expire (it is
    /// closed for good already - flashTarget closes it first -, or nobody's since a printer before this one stopped).
    static void forgetPlace(PumpResume& resume) {
        auto keeper = std::move(resume.keeper);
        if(keeper) { keeper->forget(); }
        auto held     = std::move(resume.held);
        resume        = PumpResume{};
        resume.keeper = std::move(keeper);
        resume.held   = std::move(held);   // (what the log lacks, whatever place comes next)
    }

    /// The log a printer killed before this one had received and not written, into `log` (uc_log/probe/Replay.hpp): asked
    /// once, before the first connection - it needs no probe.
    static void replayKilled(PumpResume&                       resume,
                             uc_log::printer::KilledLog const& log) {
        if(resume.keeper) { uc_log::probe::replayKilled(*resume.keeper, log); }
    }

    /// The last boot the printer before this one had in its log (KeptPlace::read), where its place is one at this probe on
    /// the printer's target; asked once a source has not taken that place yet.
    [[nodiscard]] std::optional<ReadBoot> readBefore(PumpResume const& resume) const {
        auto const* const place = resume.keeper ? resume.keeper->offered() : nullptr;
        if(place == nullptr || place->serial != serialNumber()
           || place->target != resume.keeper->target())
        {
            return std::nullopt;
        }
        return place->read;
    }

    /// Where the place the printer before this one left stands in a session of another image than the one whose
    /// catalog's text is `strings`, or the source before found a boot of such an image next in its place: how that
    /// session's rest, or that boot, is decoded. nullopt: the same image, or no such place.
    static std::optional<uc_log::printer::OtherImage> otherImage(PumpResume&      resume,
                                                                 std::string_view strings) {
        if(!resume.keeper) { return std::nullopt; }
        if(std::exchange(resume.placesImage, false)) {
            return uc_log::printer::OtherImage{
              .logRings = resume.logRings,
              .strings  = resume.keeper->strings(KeptPlace{.strings = resume.strings})};
        }
        auto const* const place = resume.keeper->offered();
        if(place == nullptr || !place->strings || place->between
           || *place->strings == PlaceKeeper::hashOf(strings) || !place->stringsFit())
        {
            return std::nullopt;
        }
        return uc_log::printer::OtherImage{.logRings = place->logRings,
                                           .strings  = resume.keeper->strings(*place)};
    }

    [[nodiscard]] std::uint32_t serialNumber() const { return client_.welcome().serial; }

    /// The probe this connection is on, its SWCLK as the attach or the last checkConnected() found it.
    [[nodiscard]] uc_log::printer::ProbeInUse inUse() const {
        using uc_log::printer::ProbeWay;
        namespace si = mp_units::si;
        return {.backend = uc_log::printer::Backend::probe,
                .serial  = client_.welcome().serial,
                .way     = onUsb() ? ProbeWay::usb : ProbeWay::network,
                .build   = std::string{std::string_view{client_.welcome().build}},
                .swclk
                = uc_log::printer::Kilohertz{speed_.numerical_value_in(si::kilo<si::hertz>)}};
    }

    /// Throws when the probe is gone or has lost the target.
    void checkConnected() {
        auto const status = client_.call(W::Status{});
        speed_            = status.speed;
        lookAtHealth(status.counters);
        if(!status.attached) { throw std::runtime_error{"the probe has lost the target"}; }
    }

    // ---- memory
    void readMemory(std::uint32_t        address,
                    std::span<std::byte> out) {
        // the chunks of a long read are asked before the first answer is read: their round trips overlap
        std::size_t done{};
        while(done != out.size()) {
            std::array<std::uint32_t, pipelineDepth> tags{};
            std::array<std::size_t, pipelineDepth>   sizes{};
            std::size_t                              asked{};
            std::size_t                              at{done};
            while(asked != pipelineDepth && at != out.size()) {
                auto const n = std::min(out.size() - at, Limit::accessBytes);
                W::Access  access{};
                access.ops.push_back(AccessOp{.kind    = AccessKind::read,
                                              .address = address + static_cast<std::uint32_t>(at),
                                              .size    = static_cast<std::uint32_t>(n)});
                tags[asked]  = client_.send(access);
                sizes[asked] = n;
                ++asked;
                at += n;
            }
            std::optional<Refused> refused;
            for(std::size_t i = 0; i != asked; ++i) {
                try {
                    auto const answer = client_.template receive<W::Access>(tags[i]);
                    if(refused) { continue; }
                    if(answer.data.size() != sizes[i]) {
                        throw LinkError{"the probe answered a read with another number of bytes"};
                    }
                    std::ranges::copy(answer.data, out.subspan(done).begin());
                    done += sizes[i];
                } catch(Refused const& e) {
                    // the answers behind it are still taken: the next request's answer must be the next one read
                    if(!refused) { refused = e; }
                }
            }
            if(refused) {
                if(othersHaveIt(*refused)) { continue; }
                throw Refused{*refused};
            }
        }
        targetFree();
    }

    void writeMemory(std::uint32_t              address,
                     std::span<std::byte const> data) {
        std::size_t done{};
        while(done != data.size()) {
            auto const n = std::min(data.size() - done, Limit::accessBytes);
            W::Access  access{};
            access.ops.push_back(AccessOp{.kind    = AccessKind::write,
                                          .address = address + static_cast<std::uint32_t>(done),
                                          .size    = static_cast<std::uint32_t>(n)});
            access.data.assign(data.begin() + static_cast<std::ptrdiff_t>(done),
                               data.begin() + static_cast<std::ptrdiff_t>(done + n));
            askTarget(access);
            done += n;
        }
    }

    void writeWord(std::uint32_t address,
                   std::uint32_t value) {
        W::Access access{};
        access.ops.push_back(
          AccessOp{.kind = AccessKind::writeWord, .address = address, .value = value});
        askTarget(access);
    }

    // ---- the core
    bool isHalted() { return askTarget(W::CoreStatus{}).halted; }

    void halt() { askTarget(W::Halt{}); }

    void go() { askTarget(W::Go{}); }

    void clearAllBreakpoints() { askTarget(W::ClearBreakpoints{}); }

    std::uint32_t readRegister(CoreRegister r) {
        auto const answer = askTarget(W::ReadRegisters{.which = 1U << static_cast<unsigned>(r)});
        if(answer.values.size() != 1) {
            throw LinkError{"the probe answered a register read with another number of registers"};
        }
        return answer.values.front();
    }

    void writeRegister(CoreRegister  r,
                       std::uint32_t value) {
        askTarget(W::WriteRegister{.index = static_cast<std::uint8_t>(r), .value = value});
    }

    // ---- resets
    /// 2: through the reset line (the J-Link's number for it); anything else: AIRCR.SYSRESETREQ.
    void setResetType(std::uint8_t type) { resetType_ = type; }

    /// Written before every reset (what a chip needs set for its reset to reach everything).
    void setPreResetCommands(std::vector<JLink::MemoryWrite> writes) {
        if(writes.size() > Limit::resetWrites) {
            throw std::runtime_error{fmt::format("{} pre-reset writes: a probe takes {}",
                                                 writes.size(),
                                                 Limit::resetWrites)};
        }
        preReset_ = std::move(writes);
    }

    /// The target reset, by the kind setResetType() chose; it runs afterwards (the reader halts it where it wants it
    /// halted).
    void resetTarget() { reset(resetKind(), lineLow); }

    /// One pulse of the reset line; the target runs.
    void pulseResetPin(std::chrono::milliseconds low = lineLow) { reset(ResetKind::line, low); }

    // ---- RTT
    /// The probe's own reading of the control block at `block` as the reader's source (`announced`: the image's
    /// announced-reset block, ProbeRtt::open), the stream channel opened for
    /// it with the first call. nullptr: the probe finds no such block. `resume`: the printer's place in the probe's
    /// stream, the caller's to keep from one connection to the next (a new one for a new target or image). One
    /// source a connection: a second one would read a stream the first has read from.
    std::unique_ptr<uc_log::printer::RttSource<BasicProbeTransport>>
    openPump(std::uint32_t                                    block,
             std::uint32_t                                    totalBuffers,
             std::optional<std::uint32_t>                     epochAddress,
             std::optional<std::uint32_t>                     announced,
             typename ProbeRtt<BasicProbeTransport>::NameRead nameRead,
             typename ProbeRtt<BasicProbeTransport>::MessageF say,
             typename ProbeRtt<BasicProbeTransport>::MessageF sayError,
             PumpResume&                                      resume) {
        if(pumped_) {
            throw std::logic_error{"a second RTT source on one connection to the probe"};
        }
        if(!client_.hasStream()) { client_.openStream(streamChannel()); }
        auto source = ProbeRtt<BasicProbeTransport>::open(client_,
                                                          block,
                                                          totalBuffers,
                                                          epochAddress,
                                                          announced,
                                                          std::move(nameRead),
                                                          std::move(say),
                                                          std::move(sayError),
                                                          resume);
        pumped_     = source != nullptr;
        if(source) { source->profileInto(profile_); }
        return source;
    }

    // ---- what the probe does by itself
    /// One wait on the probe, `asked.most` long at most; this thread is in here for as long.
    uc_log::printer::target_op::Waited wait(uc_log::printer::target_op::Wait const& asked) {
        using uc_log::printer::target_op::WaitFor;
        auto const what = [&] {
            switch(asked.what) {
            case WaitFor::changed:  return uc_log::probe::WaitFor::changed;
            case WaitFor::equal:    return uc_log::probe::WaitFor::equal;
            case WaitFor::notEqual: return uc_log::probe::WaitFor::notEqual;
            case WaitFor::below:    return uc_log::probe::WaitFor::below;
            case WaitFor::above:    return uc_log::probe::WaitFor::above;
            }
            throw std::logic_error{"a wait for something the probe protocol has no name for"};
        }();
        auto const waited
          = askTarget(W::Wait{.address = asked.address,
                              .size    = static_cast<std::uint8_t>(asked.size),
                              .mask    = asked.mask,
                              .what    = what,
                              .value   = asked.value,
                              .timeout = std::chrono::duration_cast<Millis>(asked.most)},
                      asked.most + Client::defaultTimeout);
        return {.met = waited.met, .first = waited.first, .last = waited.last};
    }

    /// A profile nobody has polled for this long is nobody's any more: the next start ends it and takes its place.
    static constexpr std::chrono::milliseconds profileAbandoned{2000};

    /// The probe samples the program counter of the cores in `cores` (bit n: core n; 0: the one this transport is
    /// attached to) for `duration`, and tells what it sampled on the stream: profilePoll() has it. One at a time.
    void profileStart(std::uint8_t              cores,
                      std::chrono::milliseconds duration) {
        // (what a profile before this one still tells: the probe is busy with it until it is rid of that)
        readStream();
        bool leftBehind{};
        if(profile_.running()) {
            // one at a time: whoever asked for it looks at it again and again
            if(uc_log::printer::Clock::now() - profilePolled_ < profileAbandoned) {
                throw std::runtime_error{"a profile runs already"};
            }
            // left behind by whoever asked for it: it is ended, and what it still tells is no run of the sum's
            client_.call(W::ProfileStop{});
            profile_.drop();
            leftBehind = true;
        }
        if(!client_.hasStream()) { client_.openStream(streamChannel()); }
        try {
            auto const started = client_.call(
              W::ProfileStart{.cores = cores != 0 ? cores : static_cast<std::uint8_t>(1U << core_),
                              .mode  = ProfileMode::counts,
                              .duration = std::chrono::duration_cast<Millis>(duration)});
            profile_.begin(started.run);
        } catch(Refused const& e) {
            // the probe has not told all of the one just stopped yet
            if(leftBehind && e.why == Failure::busy) {
                throw std::runtime_error{
                  "the profile before this one is only now being stopped: ask again"};
            }
            throw;
        }
        profilePolled_ = uc_log::printer::Clock::now();
    }

    /// How the profile stands; one that has ended is handed out whole, once.
    uc_log::printer::Profile profilePoll() {
        profilePolled_ = uc_log::printer::Clock::now();
        readStream();
        return profile_.taken();
    }

    /// The profile ends now: what it has not told yet follows on the stream, then its end.
    void profileStop() {
        if(profile_.running()) { client_.call(W::ProfileStop{}); }
    }

    // ---- not a probe's
    void stopRtt() {}

    // ---- flash
    /// A flashing of this client's begins (Wire.hpp FlashBegin), once no other client of the probe flashes (as
    /// askTarget waits for that) and the target's flash part is not busy any more (PartWait). Whoever asks ends it:
    /// FlashRun, or a FlashEnd.
    W::FlashBegun beginFlashing() {
        PartWait part{say_};
        while(true) {
            try {
                auto begun = client_.call(W::FlashBegin{.size = std::nullopt}, flashBeginPatience);
                targetFree();
                part.ready();
                return begun;
            } catch(Refused const& e) {
                if(!stop_.stop_requested() && part.goesOn(e)) {
                    targetFree();
                } else if(!othersHaveIt(e)) {
                    throw;
                }
            }
        }
    }

    /// `hexFile`'s image into the target's flash (uc_log/probe/ProbeFlash.hpp: the sectors it touches, planned,
    /// staged, written and verified by the target's SHA-256 a unit at a time, its first sector last), then the target
    /// reset and halted at its reset vector (Wire.hpp Reset::haltAtVector): the probe's FlashEnd resets the chip with
    /// core 0 caught at its vector, and the Reset behind it is the one every flash makes; the reader's own reset behind
    /// a flash (RttReaderImpl.hpp flashTarget) lets it run. JLink::flash resets nothing itself; what
    /// JLINK_DownloadFile leaves the core in is not documented (not checked: UM08001 says nothing about it).
    /// Throws: before anything is asked of the probe, a file that is no image; once the probe flashes, every failure
    /// after the FlashEnd that ends it (the target let run: Wire.hpp flashRunsAfterFailure) - and for a connection that
    /// is gone the probe ends it itself (Wire.hpp, FlashBegin).
    void flash(std::string const& hexFile) {
        auto const began = Clock::now();
        auto const image = readImage(hexFile);
        if(!image) { throw std::runtime_error{fmt::format("not flashed: {}", image.error())}; }
        auto const   begun = beginFlashing();
        FlashOutcome outcome;
        try {
            outcome = FlashRun{client_, begun}.run(*image);
        } catch(LinkError const&) {
            sayError_(
              "the connection to the probe is gone in the middle of a flashing: "
              "the probe ends it itself");
            throw;
        } catch(std::exception const& e) {
            // FlashEnd not answered: the probe ends the flashing when this connection goes
            throw std::runtime_error{fmt::format("flashing {}: {}", hexFile, e.what())};
        }
        if(outcome.failure) {
            throw std::runtime_error{fmt::format("flashing {}: {}", hexFile, *outcome.failure)};
        }
        reset(resetKind(), lineLow, true);
        say_(
          flashedLine(hexFile,
                      outcome,
                      std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began)));
    }

    /// An image that lives in RAM, loaded and started as jlink/JLink.hpp flashRamImage does it (and the SDK's J-Link
    /// script for a RAM_ONLY image): what a reset does, done by hand with this image's vector table. What differs in
    /// the code: JLink::flashRamImage calls resetTarget() and then halt(), here one Reset asks for the core halted at
    /// its reset vector (Wire.hpp Reset::haltAtVector); and the image is written by memory accesses,
    /// Limit::accessBytes at a time, where the J-Link path downloads the file; and the core's registers are set before
    /// the image is written, not after it. That is for what a J-Link has no word for: another client of the probe
    /// that flashes the target while this sequence runs has used its RAM, run the chip's routines on the core and
    /// reset it. A request refused meanwhile (busy) says so; one that fell between two requests leaves the core not
    /// halted where it was set up - the last look before the Go. The image is not started then, the error says why,
    /// and the reader's next attempt loads it whole again. What stays open is a flashing begun and ended between that
    /// last look and the Go.
    void flashRamImage(std::string const&          hexFile,
                       JLink::RamImageStart const& start) {
        auto const image = readImage(hexFile);
        if(!image) {
            throw std::runtime_error{fmt::format("RAM image not loaded: {}", image.error())};
        }
        reset(resetKind(), lineLow, true);
        auto const seen = othersFlashings_;
        try {
            loadRamImage(*image, start);
        } catch(std::exception const&) {
            if(othersFlashings_ != seen) { throw ramImageOverrun(); }
            throw;
        }
        if(othersFlashings_ != seen) { throw ramImageOverrun(); }
        // not askTarget's wait: a flashing that begins now has the RAM the image is in
        try {
            client_.call(W::Go{});
        } catch(Refused const& e) {
            if(e.why == Failure::busy) { throw ramImageOverrun(); }
            throw;
        }
        say_(fmt::format("RAM image started: VTOR {:#010x}, MSP {:#010x}, PC {:#010x}",
                         start.vectorTable,
                         start.initialSp,
                         start.resetVector & ~1U));
    }

    /// For what the reader does not ask: the raw layer, the probe's status.
    [[nodiscard]] Client& client() UC_LOG_LIFETIMEBOUND { return client_; }

private:
    // The core halted at its reset vector set up as a reset with the image's vector table would leave it, the image
    // written behind that and read back, and the core looked at once more: still halted with the PC and MSP it was
    // given - anything that ran it or reset it in between (another client's flashing) shows there. flashRamImage
    // starts it.
    void loadRamImage(std::span<uc_log::printer::HexSegment const> image,
                      JLink::RamImageStart const&                  start) {
        if(!isHalted()) { throw std::runtime_error{"RAM image: the core did not halt"}; }
        // the registers first: a reset behind them (VTOR's and the NVIC's too) shows in them
        auto const pc = start.resetVector & ~1U;
        writeRegister(CoreRegister::msp, start.initialSp);
        writeRegister(CoreRegister::xpsr, JLink::resetXpsr);
        writeRegister(CoreRegister::pc, pc);
        clearNvic();
        writeWord(JLink::vtorAddress, start.vectorTable);
        for(auto const& segment : image) { writeMemory(segment.address, segment.data); }
        // the table's words read back: a download that did not land is an error, not a jump into stale RAM
        std::array<std::byte, 8> raw{};
        readMemory(start.vectorTable, raw);
        auto const sp     = uc_log::printer::le32(raw, 0);
        auto const vector = uc_log::printer::le32(raw, 4);
        if(sp != start.initialSp || vector != start.resetVector) {
            throw std::runtime_error{
              fmt::format("RAM image: the target holds {:#010x} {:#010x} at the vector table "
                          "{:#010x} after the download, the image {:#010x} {:#010x}",
                          sp,
                          vector,
                          start.vectorTable,
                          start.initialSp,
                          start.resetVector)};
        }
        auto const set
          = isHalted() ? std::optional{askTarget(W::ReadRegisters{.which = setUp})} : std::nullopt;
        if(!set || set->values.size() != 2 || set->values[0] != pc
           || set->values[1] != start.initialSp)
        {
            throw std::runtime_error{
              "RAM image not started: the core is not halted where it was set up - something ran "
              "or reset it while the image was loaded"};
        }
    }

    // ReadRegisters of PC (DCRSR.REGSEL 15) and MSP (17), answered in that order
    static constexpr std::uint32_t setUp = (1U << static_cast<unsigned>(CoreRegister::pc))
                                         | (1U << static_cast<unsigned>(CoreRegister::msp));

    static std::runtime_error ramImageOverrun() {
        return std::runtime_error{
          "RAM image not started: another client of the probe flashed the target while it was "
          "loaded (that used the target's RAM and reset it)"};
    }

    // Without an RTT source nobody else reads the stream: what it has brought, a bounded number of blocks a call (a
    // probe may tell faster than they are taken apart).
    void readStream() {
        if(pumped_ || !client_.hasStream()) { return; }
        for(unsigned n = 0; n != ProbeRtt<BasicProbeTransport>::otherBlocksAPass; ++n) {
            auto const block = client_.nextBlock(uc_log::printer::Clock::now());
            if(!block) { return; }
            profile_.take(*block);
        }
    }

    // where the probe is reached: at `host`, or on USB (`usb`) the one `probe` names
    struct Endpoint {
        std::string   host;
        std::uint16_t control{};
        std::uint16_t stream{};
        std::string   probe;
        bool          usb{};
    };

    // Where the probe is: at the host given, on USB (openControl() finds it there), else the one a search finds.
    static Endpoint reach(Connection const& connection) {
        if(connection.onUsb) {
            return Endpoint{.host    = {},
                            .control = {},
                            .stream  = {},
                            .probe   = connection.probe,
                            .usb     = true};
        }
        if(!connection.host.empty()) { return endpointOf(connection); }
        auto const picked = pick(search(), connection.probe);
        if(!picked) { throw LinkError{picked.error()}; }
        return Endpoint{.host    = picked->address,
                        .control = picked->controlPort,
                        // not known: another protocol, which the control channel's hello says
                        .stream = picked->info ? picked->info->streamPort : std::uint16_t{},
                        .probe  = connection.probe,
                        .usb    = false};
    }

    // The key in the file `path` names; nullopt: no file named. What the file holds is never said.
    static std::optional<DebugKey> debugKeyOf(std::string const& path) {
        if(path.empty()) { return std::nullopt; }
        std::ifstream in{path};
        if(!in) {
            throw std::runtime_error{fmt::format("the debug key file {:?} cannot be read", path)};
        }
        std::string const text{std::istreambuf_iterator<char>{in},
                               std::istreambuf_iterator<char>{}};
        auto const        key = parseDebugKey(text);
        if(!key) {
            throw std::runtime_error{
              fmt::format("the debug key file {:?} holds no debug key (32 hexadecimal digits)",
                          path)};
        }
        return key;
    }

    [[nodiscard]] bool onUsb() const { return endpoint_.usb; }

    // the control channel; on USB the session's stream channel into `usbStream` (kept for streamChannel())
    static std::unique_ptr<Channel> openControl(Endpoint const&           endpoint,
                                                std::unique_ptr<Channel>& usbStream) {
        if(endpoint.usb) {
            if constexpr(requires { Connector::usb(endpoint.probe); }) {
                auto channels = Connector::usb(endpoint.probe);
                usbStream     = std::move(channels.stream);
                return std::move(channels.control);
            } else {
                throw LinkError{"this connector reaches no Kvasir probe on USB"};
            }
        }
        return Connector::control(endpoint.host, endpoint.control);
    }

    // How the probe at `endpoint` is named to what installs a firmware on it: `usb`, `usb:<serial>`,
    // `host:<address>` (with its control port where that is not a probe's own).
    static std::string placeOf(Endpoint const& endpoint) {
        if(endpoint.usb) {
            return endpoint.probe.empty() || endpoint.probe == "any" ? std::string{"usb"}
                                                                     : "usb:" + endpoint.probe;
        }
        if(endpoint.control == controlPort) { return "host:" + endpoint.host; }
        return endpoint.host.contains(':')
               ? fmt::format("host:[{}]:{}", endpoint.host, endpoint.control)
               : fmt::format("host:{}:{}", endpoint.host, endpoint.control);
    }

    // The client on `control` once it has said hello as `name`. A probe of another schema: the error says which
    // probe it is and the one command that gives it the firmware of this program's schema - in a checkout of the
    // probe's firmware beside this uc_log, which builds the image from this Wire.hpp and sends it.
    static Client hello(std::unique_ptr<Channel> control,
                        Endpoint const&          endpoint,
                        std::string const&       name) {
        try {
            return Client{std::move(control), name};
        } catch(SchemaMismatch const& e) {
            throw SchemaMismatch{fmt::format(
              "{}. This probe: `just update {}` in the checkout of the probe's firmware "
              "builds its image from this uc_log and installs it",
              e.what(),
              placeOf(endpoint))};
        }
    }

    std::unique_ptr<Channel> streamChannel() {
        if(usbStream_) { return std::move(usbStream_); }
        if(onUsb()) { throw LinkError{"the USB session's stream channel was opened before"}; }
        return Connector::stream(endpoint_.host, endpoint_.stream);
    }

    // `host` with a port (HostAndPort.hpp: `host:port`, `[v6]:port`) names the control port, and the stream port
    // above it; without one the probe's own ports
    static Endpoint endpointOf(Connection const& connection) {
        auto const found = hostAndPort(connection.host);
        // 65535 is no pair's first port: the stream port would be 65536
        if(!found || found->port == std::uint16_t{0xFFFF}) {
            throw std::runtime_error{fmt::format(
              "the probe's address {:?}: no host, or what stands behind the colon is no port",
              connection.host)};
        }
        if(!found->port) {
            return Endpoint{.host    = found->host,
                            .control = connection.port,
                            .stream  = connection.streamPort,
                            .probe   = connection.probe,
                            .usb     = false};
        }
        return Endpoint{.host    = found->host,
                        .control = *found->port,
                        .stream  = static_cast<std::uint16_t>(*found->port + 1U),
                        .probe   = connection.probe,
                        .usb     = false};
    }

    static constexpr std::size_t               pipelineDepth{8};
    static constexpr std::uint8_t              resetTypeLine{2};
    static constexpr std::chrono::milliseconds lineLow{20};
    static constexpr std::chrono::milliseconds attachTimeout{5000};
    static constexpr std::chrono::milliseconds resetTimeout{5000};
    // How long a FlashBegin is waited for, before the probe has said its own patience (FlashBegun::patience, every
    // request of the flashing behind it): a bound for the probe's open of the target - its reset, the flash part
    // waited ready, the clock measured - and the clean-up behind a refusal, not a timing of a flash chip.
    static constexpr std::chrono::milliseconds flashBeginPatience{10'000};

    /// How long a request about the target waits while another client of the probe flashes it, and how often it is
    /// asked again meanwhile.
    static constexpr std::chrono::milliseconds othersFlashMost{120'000};
    static constexpr std::chrono::milliseconds othersPause{20};

    // NVIC_ICERn and NVIC_ICPRn, one register on Armv6-M (DDI0419E B3.4.4, B3.4.6), n = 0 to 15 on Armv7-M and
    // Armv8-M (DDI0553B.y D1.2.183, D1.2.184): write one to clear
    static constexpr std::uint32_t nvicIcer{0xE000'E180};
    static constexpr std::uint32_t nvicIcpr{0xE000'E280};

    [[nodiscard]] ResetKind resetKind() const {
        return resetType_ == resetTypeLine ? ResetKind::line : ResetKind::system;
    }

    void reset(ResetKind                 kind,
               std::chrono::milliseconds low,
               bool                      haltAtVector = false) {
        W::Reset request{.kind         = kind,
                         .haltAtVector = haltAtVector,
                         .low          = std::chrono::duration_cast<Millis>(low),
                         .before       = {}};
        for(auto const& w : preReset_) {
            request.before.push_back(WriteWord{.address = w.address, .value = w.value});
        }
        try {
            askTarget(request, resetTimeout);
            if(kind == ResetKind::line) { static_cast<void>(self().lineNews(true)); }
        } catch(Refused const& e) {
            if(kind != ResetKind::line || e.why != Failure::noReset) { throw; }
            // no line wired: the same reset over the two debug wires (Wire.hpp ResetKind::debug)
            if(self().lineNews(false)) {
                sayError_(
                  "the pulse of the probe's reset line did not reset the target (is it wired?): "
                  "reset over the debug wires instead");
            }
            request.kind = ResetKind::debug;
            askTarget(request, resetTimeout);
        }
    }

    // What was said of the probe itself: across the reader's connections where it keeps that (Connection::freeings).
    [[nodiscard]] SelfNews& self() UC_LOG_LIFETIMEBOUND {
        return freeings_ != nullptr ? freeings_->self() : ownSelf_;
    }

    // The probe's own health now and then (SelfNews::healthEvery): what has gone wrong in it is said.
    void lookAtHealth(Counters const& counters) {
        if(freeings_ == nullptr || !freeings_->self().healthDue(Clock::now())) { return; }
        for(auto const& line :
            freeings_->self().health(client_.call(W::Health{}), counters.slowerSteps))
        {
            (line.error ? sayError_ : say_)(line.text);
        }
    }

    // A request about the target, asked again while another client of the probe has the target (othersHaveIt).
    template<typename Request>
    typename Request::Reply askTarget(Request const&            request,
                                      std::chrono::milliseconds timeout = Client::defaultTimeout) {
        while(true) {
            try {
                auto reply = client_.call(request, timeout);
                targetFree();
                return reply;
            } catch(Refused const& e) {
                if(!othersHaveIt(e)) { throw; }
            }
        }
    }

    // The probe keeps the target for another of its clients while that one flashes it (Wire.hpp, FlashBegin), and
    // refuses this one's requests about it (busy) until its FlashEnd - the only busy they have (Wire.hpp Failure::busy;
    // a busy flash part is Failure::flashBusy, PartWait). True: such a refusal, othersFlashMost has not passed since
    // the first one (othersSince_, set then, and said), no stop is requested (Connection::stop), and othersPause is
    // waited out - ask again. The time is the wait's, not a request's: the requests asked while the target is another's
    // (a flash's FlashBegin, the reset and go of the reader's retry behind it) wait othersFlashMost together, and once
    // that is over each is refused at once, until one is answered (targetFree).
    bool othersHaveIt(Refused const& refused) {
        if(refused.why != Failure::busy || stop_.stop_requested()) { return false; }
        auto const now = Clock::now();
        if(!othersSince_) {
            othersSince_ = now;
            ++othersFlashings_;
            say_(fmt::format(
              "the probe keeps the target for another of its clients (it flashes it): "
              "this printer waits for it, {} s at most",
              std::chrono::duration_cast<std::chrono::seconds>(othersFlashMost).count()));
        }
        if(now - *othersSince_ >= othersFlashMost) {
            if(!std::exchange(othersGaveUp_, true)) {
                sayError_(fmt::format(
                  "the probe has kept the target for another of its clients for {} s: this "
                  "printer's requests about it fail until one is answered",
                  std::chrono::duration_cast<std::chrono::seconds>(now - *othersSince_).count()));
            }
            return false;
        }
        Clock::sleep_for(othersPause);
        return true;
    }

    void targetFree() {
        if(!othersSince_) { return; }
        say_(fmt::format(
          "the target is this printer's again after {} ms",
          std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - *othersSince_)
            .count()));
        othersSince_.reset();
        othersGaveUp_ = false;
    }

    // Every interrupt disabled and not pending, as a reset leaves the NVIC (a RAM image is started without one):
    // CPUID.ARCHITECTURE 0xC is Armv6-M with one register of each, the others have sixteen (CortexM.hpp).
    void clearNvic() {
        std::array<std::byte, 4> raw{};
        readMemory(uc_log::printer::cortex_m::cpuid, raw);
        auto const architecture
          = (uc_log::printer::le32(raw) >> uc_log::printer::cortex_m::cpuidArchitectureShift)
          & uc_log::printer::cortex_m::cpuidArchitectureMask;
        std::uint32_t const words = architecture == armv6m ? 1 : 16;
        for(std::uint32_t n = 0; n != words; ++n) {
            writeWord(nvicIcer + 4 * n, 0xFFFF'FFFF);
            writeWord(nvicIcpr + 4 * n, 0xFFFF'FFFF);
        }
    }

    // A connection that only talks to the probe (closePlace): no target attached.
    struct PlaceOnly {};

    BasicProbeTransport(Connection const& connection,
                        PlaceOnly)
      : endpoint_{reach(connection)}
      , client_{hello(openControl(endpoint_,
                                  usbStream_),
                      endpoint_,
                      connection.client)} {}

    // CPUID.ARCHITECTURE of Armv6-M (DDI0419E B3.2.3; CortexM.hpp has Mainline's)
    static constexpr std::uint32_t armv6m{0xC};

    // on USB: the session's stream channel, until the RTT source or a profile takes it (before client_, whose
    // initialiser fills it)
    std::unique_ptr<Channel> usbStream_{};

    Endpoint                           endpoint_;
    Client                             client_;
    std::uint8_t                       core_{};    // the chip's core this transport is attached to
    KiloHertz                          speed_{};   // SWCLK as the probe last said it (inUse())
    std::uint8_t                       resetType_{};
    std::vector<JLink::MemoryWrite>    preReset_{};
    bool                               pumped_{};   // openPump() gave a source
    ProfileSum                         profile_{};
    uc_log::printer::Clock::time_point profilePolled_{};   // the profile's start, or its last poll
    std::function<void(std::string_view)> say_;   // what the user reads as the tool's messages
    std::function<void(std::string_view)> sayError_;
    std::stop_token                       stop_;         // Connection::stop
    uc_log::probe::Freeings*              freeings_{};   // Connection::freeings
    SelfNews                              ownSelf_{};    // without them
    unsigned
      othersFlashings_{};   // busy waits begun: another client's flashings this transport waited out
    std::optional<Clock::time_point>
         othersSince_{};    // the busy wait's first refusal, until a request is answered
    bool othersGaveUp_{};   // that wait is over: refusals fail at once
};

using ProbeTransport = BasicProbeTransport<TcpConnector>;

}   // namespace uc_log::probe
