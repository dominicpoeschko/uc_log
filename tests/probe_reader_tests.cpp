// The printer's reader on a Kvasir debug probe: the reader loop as the printer runs it, its transport the probe's
// (uc_log/probe/ProbeTransport.hpp) on the fake probe (support/FakeProbe.hpp). The log comes out of the target's ring
// by the probe's own reading, told on the stream channel (uc_log/probe/ProbeRtt.hpp) - or, asked for, by the printer's
// through the probe's memory reads; target requests, resets seen and made, a boot the probe's reader sees, a
// session's end, two printers on one probe, a probe that goes and comes back, a target without its control block yet;
// a control request's wait and its sample of the program counter, done by the probe while the log runs; a flash through
// the probe, one that fails and is tried again, a second printer told of the first one's flashing, and a printer
// stopped while another client flashes; the reader on USB (support/FakeUsbPort.hpp in front of the fake probe), the
// cable pulled and put back.
// Every wait is on the printer's virtual clock.
#include "remote_fmt/catalog.hpp"
#include "remote_fmt/wire.hpp"
#include "support/Check.hpp"
#include "support/FakeProbe.hpp"
#include "support/FakeRtt.hpp"
#include "support/FakeUsbPort.hpp"
#include "support/HexFile.hpp"
#include "support/PieceRecords.hpp"
#include "uc_log/detail/RttEpoch.hpp"
#include "uc_log/host_rtt/AnnouncedReset.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/ControlAnswer.hpp"
#include "uc_log/printer/ControlProtocol.hpp"
#include "uc_log/printer/HexImage.hpp"
#include "uc_log/printer/MessageLog.hpp"
#include "uc_log/printer/Profile.hpp"
#include "uc_log/printer/RttReaderImpl.hpp"
#include "uc_log/printer/TargetOp.hpp"
#include "uc_log/probe/ProbeFlash.hpp"
#include "uc_log/probe/ProbeTransport.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace probe_reader {
using namespace std::chrono_literals;
using namespace uc_log::probe;
using uc_log::printer::Clock;
using uc_log_test_probe::FakeProbe;

struct FakeConnector {
    static inline FakeProbe* probe = nullptr;
    /// The probe's USB device, for a reader without a host: the case's, which outlives its reader.
    static inline uc_log_test_probe::FakeUsbPort::Device* usbDevice = nullptr;

    static std::unique_ptr<Channel> control(std::string const& /*host*/,
                                            std::uint16_t /*port*/) {
        return probe->control();
    }

    static std::unique_ptr<Channel> stream(std::string const& /*host*/,
                                           std::uint16_t /*port*/) {
        return probe->stream();
    }

    static UsbChannels usb(std::string const& /*probe*/) {
        if(usbDevice == nullptr) { throw LinkError{"no Kvasir probe on USB"}; }
        // a port that shares the case's device without owning it
        return usbChannels(std::make_unique<uc_log_test_probe::FakeUsbPort>(
          std::shared_ptr<uc_log_test_probe::FakeUsbPort::Device>{
            std::shared_ptr<uc_log_test_probe::FakeUsbPort::Device>{},
            usbDevice}));
    }
};

using Transport = BasicProbeTransport<FakeConnector>;
}   // namespace probe_reader

// the reader's members for this transport, every one of them
template struct BasicRttReader<probe_reader::Transport>;

namespace probe_reader {
using Reader = BasicRttReader<Transport>;

namespace {
    constexpr std::uint32_t ramBase = 0x2000'1000;
    constexpr std::size_t   ramSize = 0x800;
    constexpr std::uint32_t epochAt
      = ramBase + 0x700;   // the image's RTT epoch, where a case has one
    constexpr std::uint32_t announcedAt
      = ramBase + 0x780;   // the image's announced-reset block, where a case has one

    inline constexpr std::array<uc_log::test::RingSpec, 1> ring{
      uc_log::test::RingSpec{.buffer = ramBase + 0x100, .size = 1024}
    };

    // one cataloged remote_fmt frame with no arguments
    std::vector<std::byte> frame(std::uint8_t catalogId) {
        return {remote_fmt::protocol::startMarker,
                std::byte{catalogId},
                std::byte{0},
                remote_fmt::protocol::endMarker};
    }

    template<typename Predicate>
    bool waitFor(Predicate&&               predicate,
                 std::chrono::milliseconds timeout) {
        auto const deadline = Clock::now() + timeout;
        while(Clock::now() < deadline) {
            if(predicate()) { return true; }
            Clock::sleep_for(5ms);
        }
        return predicate();
    }

    // What a reader said: log entries, and every message whatever its level.
    struct Said {
        std::mutex                  mutex;
        std::vector<std::string>    entries;
        std::vector<std::string>    messages;
        std::vector<std::string>    restarts;   // ReaderSink::bootCountRestart: why
        uc_log::printer::MessageLog log;
        /// The sink's afterWritten (empty: the lines count as written at once).
        std::function<void(std::function<void(std::optional<uc_log::printer::WrittenLog> const&)>)>
          afterWritten{};
        /// The sink's writeAll (empty: everything is written at once).
        std::function<std::optional<uc_log::printer::WrittenLog>()> writeAll{};
        /// The build's string catalog: the text of its one line.
        std::string catalog{"hello through the probe"};

        Said() {
            log.addObserver([this](uc_log::printer::MessageLog::Said const& said) {
                std::scoped_lock<std::mutex> const lock{mutex};
                messages.emplace_back(said.text);
            });
        }

        Said(Said const&)            = delete;
        Said& operator=(Said const&) = delete;

        std::size_t entryCount() {
            std::scoped_lock<std::mutex> const lock{mutex};
            return entries.size();
        }

        bool anyMessage(std::string_view needle) { return messagesWith(needle) != 0; }

        // the resets nobody announced the printer told, whatever it knew them by
        std::size_t resetsTold() {
            return messagesWith("the target was reset from outside the printer")
                 + messagesWith("the target was reset while this RTT session began")
                 + messagesWith("the target booted again");
        }

        std::size_t messagesWith(std::string_view needle) {
            std::scoped_lock<std::mutex> const lock{mutex};
            return static_cast<std::size_t>(
              std::ranges::count_if(messages,
                                    [&](std::string const& m) { return m.contains(needle); }));
        }

        std::vector<std::string> restartsSaid() {
            std::scoped_lock<std::mutex> const lock{mutex};
            return restarts;
        }

        void dump() {
            std::scoped_lock<std::mutex> const lock{mutex};
            for(auto const& m : messages) { std::printf("    said: %s\n", m.c_str()); }
        }
    };

    // A reader on the probe `FakeConnector` names, saying into `said`. `epoch`: the image has an RTT epoch. `hexFile`:
    // the build's image, what a flash writes. `onUsb`: the probe on USB (--usb_probe any). `countAt`: where the image
    // counts its boots that logged (ImageSource::loggedBoots); nullopt: it does not. `announced`: the image has an
    // announced-reset block at announcedAt. `refuses`: a decode gate (ImageSource::decodeGate) that says no while it
    // is set - the target runs another image than the build's files. `cutsRecords`: a full ring cuts the image's records
    // (ImageSource::cutsRecords). `onCatalog`: as the strings are asked for.
    std::unique_ptr<Reader>
    makeReader(Said&                                                   said,
               std::string                                             device,
               uc_log::printer::ReaderOptions                          options,
               bool                                                    epoch,
               std::string const&                                      hexFile      = "fake.hex",
               bool                                                    onUsb        = false,
               std::optional<std::uint32_t>                            countAt      = std::nullopt,
               bool                                                    announced    = false,
               std::shared_ptr<std::atomic<bool>> const&               refuses      = {},
               std::function<void(uc_log::printer::DirectMemoryRead const&,
                                  uc_log::printer::LeaveCheck const&)> sessionStart = {},
               bool                                                    cutsRecords  = false,
               std::function<void()>                                   onCatalog    = {}) {
        using Gate = std::function<bool(uc_log::printer::DirectMemoryRead const&,
                                        uc_log::printer::LeaveCheck const&)>;
        return std::make_unique<Reader>(
          uc_log::printer::ReaderConnection{.host        = onUsb ? "" : "192.0.2.7",
                                            .device      = std::move(device),
                                            .speed       = 25'000,
                                            .probe       = "",
                                            .scriptFile  = "",
                                            .kvasirOnUsb = onUsb},
          uc_log::printer::ReaderSink{
            .messages = said.log,
            .entry =
              [&said](std::size_t, std::string_view msg, std::optional<remote_fmt::catalog_id>) {
                  std::scoped_lock<std::mutex> const lock{said.mutex};
                  said.entries.emplace_back(msg);
              },
            .unreadBoots = {},
            .bootCountRestart =
              [&said](std::string_view why) {
                  std::scoped_lock<std::mutex> const lock{said.mutex};
                  said.restarts.emplace_back(why);
              },
            .afterWritten = said.afterWritten,
            .writeAll     = said.writeAll},
          uc_log::printer::ImageSource{
            .block   = []() { return uc_log::printer::RttBlockInfo{ramBase, 1}; },
            .hexFile = [hexFile]() { return hexFile; },
            .catalog =
              [text = said.catalog, asked = std::move(onCatalog)]() {
                  if(asked) { asked(); }
                  return std::unordered_map<std::uint16_t, std::string>{
                    {0, text + '\x1e'}
                  };
              },
            .catalogText = [text = said.catalog]() { return text; },
            .catalogAt =
              [](std::filesystem::path const& file) {
                  std::ifstream in{file};
                  return std::optional{std::unordered_map<std::uint16_t, std::string>{
                    {0, std::string{std::istreambuf_iterator<char>{in}, {}} + '\x1e'}}};
              },
            .announcedReset =
              [announced]() {
                  return announced ? std::optional{announcedAt} : std::optional<std::uint32_t>{};
              },
            .rttEpoch
            = [epoch]() { return epoch ? std::optional{epochAt} : std::optional<std::uint32_t>{}; },
            .loggedBoots    = [countAt]() { return countAt; },
            .cutsRecords    = [cutsRecords]() { return cutsRecords; },
            .decodeGate     = refuses ? Gate{[refuses](uc_log::printer::DirectMemoryRead const&,
                                                       uc_log::printer::LeaveCheck const&) {
                return !refuses->load();
            }}
                                      : Gate{},
            .onSessionStart = std::move(sessionStart)},
          std::move(options));
    }

    bool logged(Said&                     said,
                std::size_t               entries,
                std::chrono::milliseconds timeout = 4s) {
        bool const ok = waitFor([&] { return said.entryCount() >= entries; }, timeout);
        if(!ok) { said.dump(); }
        return ok;
    }

    // A fake probe whose target has RAM with an RTT control block and one up ring, and the reader on it. The members a
    // case touches while the reader runs are the probe's, under its mutex.
    struct Bench {
        FakeProbe                          probe{};
        uc_log::test::FakeMemory           memory{ramOf(probe), ramBase};
        uc_log::test::FakeRttBlock         rtt{memory, ramBase, ring};
        Said                               said{};
        std::string                        hexFile{"fake.hex"};   // the build's image
        std::optional<std::uint32_t>       countAt{};             // makeReader's
        bool                               announced{};           // makeReader's
        std::shared_ptr<std::atomic<bool>> refuses{};             // makeReader's
        bool                               cutsRecords{};         // makeReader's
        /// makeReader's: at every session start (jlinkPrinter: the firmware check)
        std::function<void(uc_log::printer::DirectMemoryRead const&,
                           uc_log::printer::LeaveCheck const&)>
                                sessionStart{};
        std::function<void()>   onCatalog{};   // makeReader's
        std::unique_ptr<Reader> reader{};

        Bench() { FakeConnector::probe = &probe; }

        // the target's RAM, made in the probe before the block is laid into it
        static std::span<std::byte> ramOf(FakeProbe& probe UC_LOG_LIFETIMEBOUND) {
            probe.addRegion(ramBase, ramSize);
            return probe.regions.at(ramBase);
        }

        ~Bench() {
            reader.reset();
            FakeConnector::probe = nullptr;
        }

        Bench(Bench const&)            = delete;
        Bench& operator=(Bench const&) = delete;

        void start(std::string                    device  = "RP2350_M33_0",
                   uc_log::printer::ReaderOptions options = {},
                   bool                           epoch   = false,
                   bool                           onUsb   = false) {
            reader = makeReader(said,
                                std::move(device),
                                std::move(options),
                                epoch,
                                hexFile,
                                onUsb,
                                countAt,
                                announced,
                                refuses,
                                sessionStart,
                                cutsRecords,
                                onCatalog);
        }

        void log(unsigned lines) {
            std::scoped_lock<std::mutex> const lock{probe.mutex};
            for(unsigned i = 0; i != lines; ++i) { rtt.produce(0, frame(0)); }
        }

        bool logged(std::size_t               entries,
                    std::chrono::milliseconds timeout = 4s) {
            return probe_reader::logged(said, entries, timeout);
        }
    };

    void logThroughTheProbe() {
        Bench bench;
        bench.log(3);
        bench.start();
        CHECK(bench.logged(3), "three lines out of the ring, read by the probe");
        {
            std::scoped_lock<std::mutex> const lock{bench.said.mutex};
            CHECK(bench.said.entries.size() == 3
                    && bench.said.entries[0].contains("hello through the probe"),
                  "decoded with the image's catalog");
        }
        CHECK(bench.said.anyMessage("Kvasir probe 00C0FFEE"),
              "the probe is named in the tool messages");
        CHECK(bench.said.anyMessage("start Kvasir probe") && !bench.said.anyMessage("jlink"),
              "the connection said by the transport's name, not the J-Link's");
        CHECK(bench.said.anyMessage("RTT read by the probe at 0x20001000"),
              "the probe reads the rings, and the printer says so");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.attaches != 0
                    && bench.probe.lastAttach.speedCap
                         == 25'000 * mp_units::si::kilo<mp_units::si::hertz>,
                  "attached at the reader's speed");
            CHECK(bench.probe.rttOpens == 1 && bench.probe.pumping(), "the probe's pump runs");
        }
        bench.log(200);
        CHECK(bench.logged(203), "and 200 more, the ring wrapping");
        using uc_log::printer::Kilohertz;
        using uc_log::printer::ProbeWay;
        auto const probe = bench.reader->probeInUse();
        CHECK(probe && probe->serial == 0x00C0'FFEE, "the probe's serial number is the reader's");
        CHECK(probe && probe->way == ProbeWay::network && probe->build == bench.probe.build
                && probe->swclk == Kilohertz{25'000},
              "and the way to it, its firmware's build, the clock the attach got");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.slowedTo = 12'500 * mp_units::si::kilo<mp_units::si::hertz>;
        }
        CHECK(waitFor(
                [&] {
                    auto const now = bench.reader->probeInUse();
                    return now && now->swclk == Kilohertz{12'500};
                },
                4s),
              "a clock the probe made slower is the clock that is told");
        CHECK(bench.reader->rttBytes() == std::uint64_t{203} * 4U, "every byte counted once");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.rttBytes == std::uint64_t{203} * 4U,
                  "all of them out of the probe's pump");
        }
    }

    // The seam between the backlog of a ring nobody read and the new log, as the probe reads it: what the target cut
    // there (its records go into the ring in pieces, LossPolicy::Silent) is said once as that and is no error.
    void fullRingCutThroughTheProbe() {
        for(bool const cuts : {true, false}) {
            Bench                    bench;
            std::vector<std::string> whole;   // how each line begins
            {
                std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                auto const left = uc_log::test::cutAtFullRing(bench.rtt, ring[0].size, frame(0));
                CHECK(left.whole == std::vector<std::uint32_t>({0, 1, 2}),
                      "the next record has its first piece in the ring, the others found no room");
                whole.assign(left.fillers, bench.said.catalog);
                for(auto const n : left.whole) { whole.push_back(uc_log::test::recordText(n)); }
            }
            bench.cutsRecords = cuts;
            bench.start();
            CHECK(bench.logged(whole.size()), "the backlog read");
            {
                std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                for(auto const n : uc_log::test::writeInPieces(bench.rtt, 500, 504)) {
                    whole.push_back(uc_log::test::recordText(n));
                }
            }
            CHECK(bench.logged(whole.size()), "and the log goes on");
            Clock::sleep_for(500ms);
            {
                std::scoped_lock<std::mutex> const lock{bench.said.mutex};
                CHECK(bench.said.entries.size() == whole.size()
                        && std::ranges::equal(bench.said.entries,
                                              whole,
                                              [](std::string const& e, std::string const& begin) {
                                                  return e.starts_with(begin);
                                              }),
                      "every whole record, in order, and nothing else");
            }
            auto const said    = bench.said.messagesWith("ring was full when this session began");
            auto const damaged = bench.said.messagesWith("corrupted data")
                               + bench.said.messagesWith("resync")
                               + bench.said.messagesWith("damaged frame");
            CHECKF(cuts ? said == 1 && damaged == 0 : said == 0 && damaged != 0,
                   "the seam: %s (%zu times said as the target's cut, %zu as damage)",
                   cuts ? "the target's cut" : "damage, from an image that cuts no record",
                   said,
                   damaged);
        }
    }

    // A place kept while the printer was away: the ring is full as the next session opens it, by the boot behind a reset,
    // and what the session hands out first is what the probe read before. No cut is expected by the ring's size in that:
    // damage there, as far in as the ring is long, stays damage.
    void backlogOfAPlaceExpectsNoCut() {
        Bench bench;
        bench.cutsRecords = true;
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.gone = true;
        }
        CHECK(waitFor([&] { return bench.said.anyMessage("fake probe: connection closed"); }, 5s),
              "the connection is lost, the place stays");
        std::uint64_t behind{};
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            for(int i = 0; i != 225; ++i) { bench.rtt.produce(0, frame(0)); }
            bench.rtt.produce(0, std::array{std::byte{'q'}, std::byte{'q'}});
            for(int i = 0; i != 10; ++i) { bench.rtt.produce(0, frame(0)); }
            while(bench.probe.pumpOnce()) {}
            bench.probe.coreReset();
            bench.rtt.reinit(epochAt);
            static_cast<void>(bench.probe.pumpOnce());   // (the boot is seen)
            behind           = bench.rtt.fillWith(0, frame(0));
            bench.probe.gone = false;
        }
        CHECK(bench.logged(1 + 235 + behind, 20s), "back: the place's lines, then the new boot's");
        CHECKF(bench.said.messagesWith("corrupted data removed 2 bytes") == 1
                 && bench.said.messagesWith("ring was full when this session") == 0,
               "the two bytes are damage (%zu times), no cut (%zu)",
               bench.said.messagesWith("corrupted data removed 2 bytes"),
               bench.said.messagesWith("ring was full when this session"));
        if(bench.said.messagesWith("corrupted data removed 2 bytes") != 1) { bench.said.dump(); }
    }

    // The image's announced-reset block is the probe's to know: it listens there while the printer is away.
    void announcedBlockTold() {
        Bench bench;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.setWord(announcedAt, uc_log::host_rtt::announced_reset::magicValue);
        }
        bench.announced = true;
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
        CHECK(bench.probe.lastRttOpen.announced == announcedAt,
              "the probe is told where the image's announced-reset block is");
    }

    void readByThePrinter() {
        Bench bench;
        bench.log(3);
        bench.start("RP2350_M33_0", uc_log::printer::ReaderOptions{.rttViaPrinter = true});
        CHECK(bench.logged(3), "three lines out of the ring, through the probe's memory reads");
        CHECK(bench.said.anyMessage("RTT read by the printer at 0x20001000"),
              "the printer reads the rings itself");
        bench.log(200);
        CHECK(bench.logged(203), "and 200 more, the ring wrapping");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.rttOpens == 0 && !bench.probe.pumping() && bench.probe.rttBytes == 0,
                  "the probe's pump is not asked");
        }
    }

    void bootSeenByTheProbe() {
        Bench bench;
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs, fenced by the image's RTT epoch");
        auto const sessions = bench.reader->sessionCount();
        {
            // a boot nobody announced and no reset flag tells (the probe's pump sees the epoch move)
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.rtt.reinit(epochAt);
            bench.rtt.produce(0, frame(0));
            bench.rtt.produce(0, frame(0));
        }
        CHECK(waitFor(
                [&] {
                    return bench.said.anyMessage(
                      "the target booted again (its RTT block was re-initialised)");
                },
                5s),
              "the boot is said");
        CHECK(waitFor([&] { return bench.reader->sessionCount() > sessions; }, 10s),
              "a new session for the new boot");
        CHECK(bench.logged(3, 10s), "which reads the new boot from its first byte: nothing twice");
        Clock::sleep_for(200ms);
        CHECK(bench.said.entryCount() == 3, "and nothing more");
    }

    void sessionEnd() {
        Bench bench;
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        // lines the firmware logs right before the printer stops: the end of the session reads them
        bench.log(5);
        bench.reader.reset();
        CHECK(bench.said.entryCount() == 6, "what the ring held when the printer stopped is read");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.rttDrains != 0 && bench.probe.rttCloses == 1,
                  "by a drain, and RTT closed on the probe");
            CHECK(!bench.probe.pumping(), "the pump stopped with its last client");
        }
        // what is logged from here on waits in the target's ring for the next printer
        bench.log(2);
        bench.start();
        CHECK(bench.logged(8), "which reads it");
    }

    void twoPrinters() {
        Bench bench;
        bench.log(2);
        bench.start();
        CHECK(bench.logged(2), "the first printer reads the log");
        Said second;
        auto other = makeReader(second, "RP2350_M33_0", {}, false);
        CHECK(waitFor(
                [&] {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    return bench.probe.rttClients() == 2;
                },
                5s),
              "a second printer joins the probe's pump");
        bench.log(3);
        CHECK(bench.logged(5), "the first gets what is logged now");
        CHECK(logged(second, 3), "and so does the second, from where it joined");
        Clock::sleep_for(100ms);
        CHECK(second.entryCount() == 3, "not what was told before it came");
        other.reset();
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.rttClients() == 1 && bench.probe.pumping(),
                  "the second gone: the pump reads on for the first");
        }
        bench.log(1);
        CHECK(bench.logged(6), "which logs on");
    }

    void targetRequests() {
        namespace op = uc_log::printer::target_op;
        Bench bench;
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.setWord(ramBase + 0x600, 0x1234'5678);
            bench.probe.registers[15] = 0x1000'0222;
        }
        std::array<uc_log::printer::TargetOp, 3> const memory{
          op::Read{ramBase + 0x600,           4},
          op::WriteWord{ramBase + 0x604, 0xCAFE'F00D},
          op::Read{ramBase + 0x604,           4}
        };
        auto const m = bench.reader->accessTarget(memory, 2000ms);
        CHECK(m.has_value() && m->size() == 3 && (*m)[0].size() == 4
                && (*m)[0][0] == std::byte{0x78} && (*m)[2][3] == std::byte{0xCA},
              "read, write a word, read it back");

        // 19 registers of 4 bytes, the program counter the 16th

        constexpr std::size_t registerBytes{19 * 4};

        constexpr std::size_t pcAt{15 * 4};

        std::array<uc_log::printer::TargetOp, 2> const halt{op::Halt{}, op::ReadRegisters{}};
        auto const                                     h = bench.reader->accessTarget(halt, 2000ms);
        CHECK(h.has_value() && h->size() == 2 && (*h)[1].size() == registerBytes
                && (*h)[1][pcAt] == std::byte{0x22} && (*h)[1][pcAt + 1] == std::byte{0x02},
              "halt, the core registers with the program counter");
        CHECK(waitFor([&] { return bench.reader->isHalted(); }, 1s),
              "the reader shows the core halted");

        std::array<uc_log::printer::TargetOp, 1> const dhcsr{
          op::WriteWord{uc_log::printer::cortex_m::dhcsr, 0xA05F'0003U}
        };
        auto const refused = bench.reader->accessTarget(dhcsr, 2000ms);
        CHECK(!refused && refused.error().contains("DHCSR is the Kvasir probe's")
                && !refused.error().contains("J-Link"),
              "a DHCSR write is refused, naming the probe, not a J-Link");

        std::array<uc_log::printer::TargetOp, 3> const go{
          op::WriteRegister{15, 0x1000'0300},
          op::ClearBreakpoints{},
          op::Go{}
        };
        auto const g = bench.reader->accessTarget(go, 2000ms);
        CHECK(g.has_value(), "write a register, clear the breakpoints, go");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.registers[15] == 0x1000'0300 && bench.probe.breakpointClears == 1
                    && !bench.probe.halted,
                  "all three reached the probe");
        }
        bench.log(2);
        CHECK(bench.logged(3), "and the log goes on");
    }

    void resetByThePrinter() {
        Bench bench;
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        auto const sessions = bench.reader->sessionCount();
        auto const result   = bench.reader->resetAndWait(10s);
        CHECK(result.has_value(), "the printer's reset succeeds");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.resets == 1 && bench.probe.lastReset.kind == ResetKind::system
                    && !bench.probe.halted,
                  "one SYSRESETREQ, the core running after it");
        }
        CHECK(bench.reader->sessionCount() > sessions, "a new session after it");
        bench.log(2);
        CHECK(bench.logged(3), "which logs");
    }

    // The probe's reset line is not wired to the target: every reset by the line falls back to the debug wires, each on
    // a connection of its own - said once, and again only behind a pulse that worked.
    void noLineSaidOnce() {
        constexpr auto said = "the pulse of the probe's reset line did not reset the target";
        Bench          bench;
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        auto const resetByLine = [&](bool wired) {
            {
                std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                bench.probe.lineWired = wired;
            }
            CHECK(bench.reader->resetAndWait(10s, {}, true).has_value(), "the reset succeeds");
        };
        resetByLine(false);
        CHECK(bench.said.messagesWith(said) == 1, "a line that is not wired: said");
        auto const connections = bench.said.messagesWith("start Kvasir probe");
        resetByLine(false);
        resetByLine(false);
        CHECK(bench.said.messagesWith("start Kvasir probe") > connections,
              "(on connections of their own)");
        CHECKF(bench.said.messagesWith(said) == 1,
               "said once, not once a connection (%zu)",
               bench.said.messagesWith(said));
        resetByLine(true);
        resetByLine(false);
        CHECK(bench.said.messagesWith(said) == 2, "it worked in between: news again");
    }

    void resetFromOutside() {
        Bench bench;
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        auto const sessions = bench.reader->sessionCount();
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.coreReset();   // somebody's reset: S_RESET_ST for this client, once
        }
        CHECK(waitFor([&] { return bench.reader->sessionCount() > sessions; }, 5s),
              "the reader sees the reset in DHCSR and begins a new session");
        bench.log(1);
        CHECK(bench.logged(2), "which logs");
    }

    // every line once, whatever happened to the connection: counted after the reader has had time for more
    bool exactly(Bench&      bench,
                 std::size_t lines) {
        if(!bench.logged(lines, 10s)) { return false; }
        Clock::sleep_for(500ms);
        return bench.said.entryCount() == lines;
    }

    // A reset from outside while the probe's stream has no room for a drain (a printer that lags behind a flooding
    // target, as over USB): the drain reads nothing and says so, the ended boot's last records are still in its rings
    // and the pump reads them into the place, in front of the new boot. The head of a record a cut block left in a
    // channel is continued there - dropped as "cut off by the reset", its tail came as corrupted bytes and the record
    // was lost without a word (one a channel at every such reset on the bench).
    void resetFromOutsideBehindAnUnfinishedDrain() {
        Bench bench;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.memory.put32(epochAt, 2);
        }
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.passesAWork = 0;   // from here the probe's passes are this test's
            bench.probe.passMost    = 6;   // a line and the first two bytes of the next
            bench.probe.drainPasses = 0;   // no room for a drain's passes
            for(unsigned i = 0; i != 3; ++i) { bench.rtt.produce(0, frame(0)); }
            static_cast<void>(bench.probe.pumpOnce());
            bench.probe.coreReset();
        }
        CHECK(waitFor([&] { return bench.said.anyMessage("reset from outside"); }, 5s),
              "the reset is seen");
        CHECK(bench.logged(2), "with the whole line of the cut block");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.passMost = Limit::rttData;
            static_cast<void>(
              bench.probe.pumpOnce());   // the ended boot's rest, read for the place
            bench.rtt.reinit(epochAt);   // the new boot
            bench.rtt.produce(0, frame(0));
            bench.rtt.produce(0, frame(0));
            bench.probe.drainPasses = 64;
            bench.probe.passesAWork = 16;
        }
        CHECK(exactly(bench, 6), "every line of both boots once");
        CHECK(!bench.said.anyMessage("cut off by the reset dropped")
                && !bench.said.anyMessage("corrupted")
                && !bench.said.anyMessage("unfinished line dropped"),
              "the cut record goes on in the next session: nothing dropped, nothing corrupted");
        if(bench.said.entryCount() != 6) { bench.said.dump(); }
    }

    // A reader asks the probe whether it still has the target with its halt look (every haltPoll, busyHaltPoll while
    // passes read), not every pass: every request takes a turn of the probe in front of its pump, and a Status a pass
    // - several hundred a second - put a hole into a 1 KiB ring's burst of 300 records with many of them.
    void statusAskedAtTheHaltLook() {
        Bench bench;
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        auto const asked = [&] {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            return bench.probe.statusRequests;
        };
        Clock::sleep_for(200ms);
        auto const before = asked();
        Clock::sleep_for(1000ms);
        auto const inASecond = asked() - before;
        CHECK(inASecond <= 1000 / 10 + 5, "at most one Status a halt look (10 ms) on a quiet ring");
        CHECK(inASecond >= 1000 / 10 / 2, "and still that often: a lost target is found");
        if(inASecond > 105 || inASecond < 50) {
            std::printf("    Status requests in 1 s: %u\n", inASecond);
        }
        bench.log(1);
        CHECK(bench.logged(2), "the log goes on");
    }

    // The case met under a flood over USB: the probe's link lags behind its pump, and the pump has met
    // the boot behind the reset and ended its session - the drain finds no pump (refused, badRequest) and takes what
    // has come; the ended boot's last blocks, a cut record's tail among them, and the session's end are still in the
    // probe's stream and come on the next connection. The head goes on there.
    void resetFromOutsideWhileTheStreamLags() {
        Bench bench;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.memory.put32(epochAt, 2);
        }
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.passesAWork = 0;   // from here the probe's passes are this test's
            bench.probe.passMost    = 6;   // a line and the first two bytes of the next
            for(unsigned i = 0; i != 3; ++i) { bench.rtt.produce(0, frame(0)); }
            static_cast<void>(bench.probe.pumpOnce());
            bench.probe.sendsBefore
              = bench.probe.streamPosition();   // what comes now waits in the probe
            bench.probe.passMost = Limit::rttData;
            static_cast<void>(bench.probe.pumpOnce());   // the cut record's tail and the last line
            bench.rtt.reinit(epochAt);                   // the boot behind the reset
            bench.rtt.produce(0, frame(0));
            bench.rtt.produce(0, frame(0));
            static_cast<void>(bench.probe.pumpOnce());   // meets it: the pump's session ends
            bench.probe.coreReset();
        }
        CHECK(waitFor([&] { return bench.said.anyMessage("reset from outside"); }, 5s),
              "the reset is seen");
        CHECK(bench.logged(2), "with the whole line that had come");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.sendHeld();
            bench.probe.passesAWork = 16;
        }
        CHECK(exactly(bench, 6), "every line of both boots once");
        CHECK(!bench.said.anyMessage("cut off by the reset dropped")
                && !bench.said.anyMessage("corrupted")
                && !bench.said.anyMessage("unfinished line dropped"),
              "the cut record goes on in the next session: nothing dropped, nothing corrupted");
        CHECK(bench.said.resetsTold() == 1,
              "one reset is told once: its boot, read behind it, is not told as another");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.rtt.reinit(epochAt);   // a boot no flag tells
            bench.rtt.produce(0, frame(0));
        }
        CHECK(exactly(bench, 7), "a later boot is read");
        CHECK(bench.said.resetsTold() == 2, "and told, as any");
        if(bench.said.entryCount() != 7 || bench.said.resetsTold() != 2
           || bench.said.anyMessage("corrupted"))
        {
            bench.said.dump();
        }
    }

    // The same reset behind a drain that read every ring to its write offset: a head there is all the ended boot
    // wrote of its record (a firmware that publishes a record in pieces) - said as cut off by the reset and dropped,
    // not handed to a session of the next boot.
    void resetFromOutsideBehindAWholeDrain() {
        Bench bench;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.memory.put32(epochAt, 2);
        }
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.rtt.produce(0, frame(0));
            auto const head = frame(0);
            bench.rtt.produce(0, std::vector<std::byte>(head.begin(), head.begin() + 2));
            bench.probe.coreReset();
        }
        CHECK(
          waitFor(
            [&] { return bench.said.anyMessage("2 bytes of a line cut off by the reset dropped"); },
            5s),
          "the head is said as cut off by the reset");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.rtt.reinit(epochAt);
            bench.rtt.produce(0, frame(0));
        }
        CHECK(exactly(bench, 3), "the lines of both boots");
        CHECK(!bench.said.anyMessage("unfinished line dropped")
                && !bench.said.anyMessage("corrupted"),
              "the head is not carried into the next boot");
        if(bench.said.entryCount() != 3) { bench.said.dump(); }
    }

    // Bytes of a record go by this printer, and the connection goes before a whole record came behind them: the
    // next session still knows of the hole - the cut record's rest is the hole's, not damage of the stream.
    void connectionGoneBehindAHole() {
        Bench bench;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.memory.put32(epochAt, 2);
        }
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.passesAWork = 0;
            for(unsigned i = 0; i != 3; ++i) { bench.rtt.produce(0, frame(0)); }
            bench.probe.passMost = 5;   // a line and the first byte of the next
            static_cast<void>(bench.probe.pumpOnce());
            bench.probe.passMost     = 1;
            bench.probe.dropNextData = true;
            static_cast<void>(bench.probe.pumpOnce());
            static_cast<void>(bench.probe.pumpOnce());   // of that record's middle
        }
        CHECK(waitFor([&] { return bench.said.anyMessage("did not reach this printer"); }, 5s),
              "the hole is seen and said");
        Clock::sleep_for(200ms);
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.gone = true;
        }
        CHECK(waitFor(
                [&] {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    return bench.probe.rttClients() == 0;
                },
                5s),
              "the connection is gone");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.passMost    = Limit::rttData;
            bench.probe.passesAWork = 16;
            bench.probe.gone        = false;
        }
        CHECK(exactly(bench, 3), "every line but the one the hole cut");
        CHECK(bench.said.anyMessage("dropped 3 bytes of lines cut by a hole"),
              "what is left of that one is said as the hole's");
        CHECK(!bench.said.anyMessage("corrupted") && !bench.said.anyMessage("stuck frame"),
              "and nothing as damage");
        if(bench.said.entryCount() != 3 || bench.said.anyMessage("corrupted")) {
            bench.said.dump();
        }
    }

    // The reset seen as a session begins (behind the look in front of it), on a kept place whose stream holds a cut
    // record, the drain without room: the head goes on in the next session as at a reset seen in a pass.
    void resetAtTheOpenBehindAnUnfinishedDrain() {
        Bench bench;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.memory.put32(epochAt, 2);
        }
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.passesAWork = 0;
            bench.probe.passMost    = 6;   // a line and the first two bytes of the next
            bench.probe.gone        = true;
        }
        CHECK(waitFor(
                [&] {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    return bench.probe.rttClients() == 0;
                },
                5s),
              "the reader's connection is gone, with RTT open");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            for(unsigned i = 0; i != 3; ++i) { bench.rtt.produce(0, frame(0)); }
            static_cast<void>(bench.probe.pumpOnce());   // read for the place: a line and a head
            bench.probe.onRttOpen = [&bench] {
                bench.probe.onRttOpen   = {};
                bench.probe.drainPasses = 0;
                bench.probe.coreReset();
            };
            bench.probe.gone = false;
        }
        CHECK(
          waitFor([&] { return bench.said.anyMessage("was reset while this RTT session began"); },
                  5s),
          "the reset is seen at the open");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.passMost = Limit::rttData;
            static_cast<void>(bench.probe.pumpOnce());   // the ended boot's rest
            bench.rtt.reinit(epochAt);
            bench.rtt.produce(0, frame(0));
            bench.rtt.produce(0, frame(0));
            bench.probe.drainPasses = 64;
            bench.probe.passesAWork = 16;
        }
        CHECK(exactly(bench, 6), "every line of both boots once");
        CHECK(!bench.said.anyMessage("cut off by the reset dropped")
                && !bench.said.anyMessage("corrupted")
                && !bench.said.anyMessage("unfinished line dropped"),
              "the cut record goes on in the next session");
        CHECK(bench.said.resetsTold() == 1,
              "one reset is told once: its boot, read behind it, is not told as another");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.rtt.reinit(epochAt);   // a boot no flag tells
            bench.rtt.produce(0, frame(0));
        }
        CHECK(exactly(bench, 7), "a later boot is read");
        CHECK(bench.said.resetsTold() == 2, "and told, as any");
        if(bench.said.entryCount() != 7 || bench.said.resetsTold() != 2) { bench.said.dump(); }
    }

    // The same with the block gone behind the reset (the boot's start clears its id before it sets it up anew): told by
    // the flag in whichever look comes first - the reset's, or the one behind the missing block - and once.
    void resetWithTheBlockGoneToldOnce() {
        Bench bench;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.memory.put32(epochAt, 2);
        }
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        auto const told = [&] {
            return bench.said.resetsTold()
                 + bench.said.messagesWith("is gone after a reset from outside");
        };
        constexpr std::size_t rounds{12};
        for(std::size_t i = 1; i <= rounds; ++i) {
            Clock::sleep_for(std::chrono::milliseconds{20 + (i * 3)});   // where the looks stand
            {
                std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                bench.rtt.clearId();
                static_cast<void>(bench.probe.pumpOnce());
                bench.probe.coreReset();
            }
            CHECK(waitFor([&] { return told() >= i; }, 5s), "the reset is told");
            {
                std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                bench.rtt.writeId();
                bench.rtt.reinit(epochAt);
                bench.rtt.produce(0, frame(0));
            }
            CHECK(bench.logged(1 + i, 10s), "its boot is read");
            CHECK(told() == i, "and told once");
        }
        CHECK(bench.said.anyMessage("is gone after a reset from outside"),
              "the look behind the missing block came first at least once");
        if(told() != rounds) { bench.said.dump(); }
    }

    void connectionCut() {
        Bench bench;
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        {
            // a block of 100 lines arrives in part, then the connection is cut
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            for(unsigned i = 0; i != 100; ++i) { bench.rtt.produce(0, frame(0)); }
            bench.probe.cutAfterBytes = 200;
        }
        CHECK(waitFor([&] { return bench.said.anyMessage("fake probe: connection cut"); }, 5s),
              "the reader meets the dead connection");
        CHECK(exactly(bench, 101), "and has every line once: the probe hands the block out again");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.rttResumes != 0,
                  "the new connection came back to the printer's place");
            // the lines arrive, their acknowledgement does not, and the connection is cut again
            bench.probe.losesAcks = true;
            for(unsigned i = 0; i != 50; ++i) { bench.rtt.produce(0, frame(0)); }
        }
        CHECK(bench.logged(151), "50 more lines are read");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.blocksKept() != 0, "the probe still keeps them: it was not told");
            bench.probe.losesAcks = false;
            bench.probe.cut();
            for(unsigned i = 0; i != 10; ++i) { bench.rtt.produce(0, frame(0)); }
        }
        CHECK(exactly(bench, 161),
              "the probe hands them out again, and the reader takes none of them twice");
        CHECK(!bench.said.anyMessage("lost") && !bench.said.anyMessage("did not reach"),
              "nothing is reported lost");
    }

    // The probe gone from the reader (a killed printer, a cut network) while the target logs four rings' worth: the
    // probe reads on into the printer's place (Wire.hpp RttOpen: a client whose connection went with RTT open), and the
    // reader that comes back
    // gets every line once - the target never waited for room, nothing is said lost.
    void awayWhileTheTargetLogs() {
        Bench bench;
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.gone = true;
        }
        CHECK(waitFor(
                [&] {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    return bench.probe.rttClients() == 0;
                },
                5s),
              "the reader's connection is gone, with RTT open");
        unsigned produced{};
        bool     waited{};
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            for(unsigned i = 0; i != 1000; ++i) {
                if(!bench.rtt.produce(0, frame(0))) {
                    static_cast<void>(bench.probe.pumpOnce());   // the probe's own loop
                    if(!bench.rtt.produce(0, frame(0))) {
                        waited = true;
                        break;
                    }
                }
                ++produced;
            }
            CHECK(bench.probe.pumping(),
                  "the pump reads for the place of the printer that is away");
            bench.probe.gone = false;
        }
        CHECK(!waited && produced == 1000,
              "the target's ring never full: the probe reads it while nobody is connected");
        CHECK(exactly(bench, 1001), "back, the reader gets every line once");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.rttResumes != 0, "at its place");
        }
        CHECK(!bench.said.anyMessage("lost") && !bench.said.anyMessage("new place"),
              "nothing is said lost");
    }

    // The reader on USB: no host, both channels one session of the probe's USB device. The cable out: the reader meets
    // it, and once the cable is in again makes the next session by itself.
    void onUsb() {
        Bench                                  bench;
        uc_log_test_probe::FakeUsbPort::Device device{bench.probe};
        FakeConnector::usbDevice = &device;
        bench.log(1);
        bench.start("RP2350_M33_0", {}, false, true);
        CHECK(bench.logged(1), "a session on USB: the log on the probe's stream channel");
        CHECK(device.opens == 1, "one USB session for both channels");
        auto const probe = bench.reader->probeInUse();
        CHECK(probe && probe->way == uc_log::printer::ProbeWay::usb && probe->serial == 0x00C0'FFEE,
              "the printer says that it is on USB, and on which probe");
        device.gone = true;
        CHECK(waitFor([&] { return bench.said.anyMessage("the probe is gone"); }, 5s),
              "the cable out: the reader meets it");
        device.gone = false;
        bench.log(1);
        CHECK(bench.logged(2), "in again: the reader makes the next session, and the log goes on");
        CHECK(device.opens >= 2, "on a session of its own");
        bench.reader.reset();
        FakeConnector::usbDevice = nullptr;
    }

    // The window's Connect: from an address to USB and back to a search, each a connection of its own way.
    void anotherWay() {
        using uc_log::printer::ConnectBy;
        using uc_log::printer::ProbeWay;
        Bench                                  bench;
        uc_log_test_probe::FakeUsbPort::Device device{bench.probe};
        FakeConnector::usbDevice = &device;
        auto const on            = [&](ProbeWay way) {
            return waitFor(
              [&] {
                  auto const now = bench.reader->probeInUse();
                  return now && now->way == way;
              },
              5s);
        };
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1) && on(ProbeWay::network) && device.opens == 0, "at an address");
        bench.reader->setConnection({.backend = uc_log::printer::Backend::probe,
                                     .by      = ConnectBy::usb,
                                     .host    = {},
                                     .probe   = {}});
        CHECK(on(ProbeWay::usb) && device.opens == 1, "Connect with USB: on the probe's USB");
        bench.log(1);
        CHECK(bench.logged(2), "and the log goes on there");
        bench.reader->setConnection({.backend = uc_log::printer::Backend::probe,
                                     .by      = ConnectBy::address,
                                     .host    = "192.0.2.7",
                                     .probe   = {}});
        CHECK(on(ProbeWay::network), "Connect with an address: off USB again");
        bench.reader.reset();
        FakeConnector::usbDevice = nullptr;
    }

    void probeGoneAndBack() {
        Bench bench;
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.gone = true;
        }
        CHECK(waitFor([&] { return bench.said.anyMessage("fake probe: connection closed"); }, 5s),
              "the lost connection is said");
        Clock::sleep_for(3s);
        std::size_t before{};
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            before           = bench.probe.clients.size();
            bench.probe.gone = false;
        }
        bench.log(1);
        CHECK(bench.logged(2, 10s), "the probe is back: the reader connects again and logs");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.clients.size() > before, "with a new hello");
        }
    }

    void noControlBlockYet() {
        Bench bench;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.rtt.clearId();   // the image has not started (a boot ROM runs)
        }
        bench.start();
        CHECK(waitFor(
                [&] {
                    return bench.said.anyMessage("waiting for the RTT control block at 0x20001000");
                },
                10s),
              "no block: the reader waits for one, and says so");
        CHECK(bench.said.entryCount() == 0, "nothing is read meanwhile");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.rtt.writeId();
        }
        bench.log(1);
        CHECK(bench.logged(1, 10s), "the block appears: the session starts and logs");
    }

    // The core held in a reset while the reader waits for a block: said, and once; a reset that ends is none.
    void coreHeldWhileWaiting() {
        Bench bench;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.rtt.clearId();
            bench.probe.heldInReset = true;
        }
        bench.start();
        auto const told = [&] {
            return bench.said.messagesWith(
              "the target does not come out of a reset, its core is held");
        };
        CHECK(waitFor([&] { return told() == 1; }, 3s), "a core held in its reset is said");
        Clock::sleep_for(2s);
        CHECK(told() == 1, "once");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.heldInReset = false;
            bench.rtt.writeId();
        }
        bench.log(1);
        CHECK(bench.logged(1, 10s), "let go: the session starts and logs");

        Bench boots;
        {
            std::scoped_lock<std::mutex> const lock{boots.probe.mutex};
            boots.rtt.clearId();
        }
        boots.start();
        for(unsigned i = 0; i != 20; ++i) {   // a boot ROM runs, and resets now and then
            Clock::sleep_for(150ms);
            std::scoped_lock<std::mutex> const lock{boots.probe.mutex};
            if(i % 4 == 0) { boots.probe.coreReset(); }
        }
        CHECK(!boots.said.anyMessage("the target does not come out of a reset"),
              "resets that end are not a core that is held");
    }

    // ---- flashing through the probe: its flash at 0x10000000 in sectors of 4 KiB, the image a hex file of three
    // sectors and a half
    constexpr std::uint32_t flashAt     = 0x1000'0000;
    constexpr std::uint32_t sectorBytes = 0x1000;
    constexpr std::size_t   imageBytes  = 0x3800;

    // The bench's probe with a flash, the build's image in a hex file named for `name`.
    struct FlashBench : Bench {
        uc_log::test::HexFile image;

        explicit FlashBench(std::string_view name)
          : image{name,
                  {uc_log::test::HexPiece{.address = flashAt,
                                          .data    = uc_log::test::countingBytes(imageBytes,
                                                                                 5)}}} {
            probe.addFlash(flashAt, 0x1'0000, sectorBytes);
            hexFile = image.path();
        }

        // whether the probe's flash holds the image, the rest of its last sector erased
        bool holdsImage() {
            std::scoped_lock<std::mutex> const lock{probe.mutex};
            auto const flash = std::span<std::byte const>{probe.regions.at(flashAt)};
            return std::ranges::equal(flash.first(imageBytes),
                                      uc_log::test::countingBytes(imageBytes, 5))
                && std::ranges::all_of(
                     flash.subspan(imageBytes, 4 * std::size_t{sectorBytes} - imageBytes),
                     [](std::byte b) { return b == std::byte{0xFF}; });
        }
    };

    // What was asked for the board of one probe - and could not be done yet - is not done on the next one's.
    void askedForAnotherBoard() {
        FlashBench bench{"probe_reader_other_board"};
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.gone = true;
        }
        CHECK(waitFor([&] { return bench.said.anyMessage("fake probe: connection closed"); }, 5s),
              "the probe is away");
        bench.reader->flash();
        bench.reader->resetTarget();
        bench.reader->setConnection({.backend = uc_log::printer::Backend::probe,
                                     .by      = uc_log::printer::ConnectBy::address,
                                     .host    = "192.0.2.8",
                                     .probe   = {}});
        CHECK(!bench.reader->probeInUse(), "no probe's serial number beside another's address");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.gone = false;
        }
        CHECK(
          waitFor([&] { return bench.said.anyMessage("a flash or a reset that was not done yet"); },
                  10s),
          "said");
        bench.log(1);
        CHECK(bench.logged(2, 10s), "the log of the next one");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.flashBegins == 0, "its flash is untouched");
        }
        CHECK(!bench.said.anyMessage("resetting target"), "and it was not reset");
        CHECK(bench.reader->flashAndWait(20s).has_value(), "one asked for there is done");
    }

    void flashThroughTheProbe() {
        FlashBench bench{"probe_reader_flash"};
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        auto const sessions = bench.reader->sessionCount();
        auto const flashed  = bench.reader->flashAndWait(20s);
        CHECK(flashed.has_value(), "the flash asked through the control path succeeds");
        if(!flashed) { bench.said.dump(); }
        CHECK(bench.holdsImage(), "the probe's flash holds the build's image");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.flashBegins == 1 && bench.probe.flashStored == 4
                    && bench.probe.flashProgrammed == 4 && bench.probe.flashEnds == 1,
                  "one flashing of the image's four sectors");
            CHECK(!bench.probe.flashing() && !bench.probe.halted,
                  "the target runs again: the reader's reset behind the flash");
        }
        CHECK(bench.said.anyMessage("flashed " + bench.hexFile + ": 4 of 4 sectors programmed"),
              "said with the probe's counts");
        CHECK(waitFor([&] { return bench.reader->sessionCount() > sessions; }, 10s),
              "a new session after it");
        bench.log(1);
        CHECK(bench.logged(2, 20s), "and the log goes on");
    }

    void flashRetried() {
        FlashBench bench{"probe_reader_flash_retried"};
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            // the sector got corrupt twice: the first attempt fails
            bench.probe.flashRefusals.push_back(
              FakeProbe::FlashRefusal{.sector = flashAt + 2 * sectorBytes,
                                      .stage  = FlashStage::staged,
                                      .times  = 2});
        }
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        auto const flashed = bench.reader->flashAndWait(30s);
        CHECK(flashed.has_value(), "a flash whose first attempt fails: tried again, and done");
        if(!flashed) { bench.said.dump(); }
        CHECK(bench.said.anyMessage("the sector at 0x10002000"), "the failed attempt is said");
        CHECK(bench.holdsImage(), "the flash holds the image");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.flashBegins == 2 && bench.probe.flashEnds == 2
                    && !bench.probe.flashing(),
                  "two flashings, each ended");
            CHECK(bench.probe.flashProgrammed == 4,
                  "the first programmed nothing (a unit is programmed once all of it is there), "
                  "the second all four");
        }
        bench.log(1);
        CHECK(bench.logged(2, 20s), "and the log goes on");
    }

    // The pause in front of the next connection attempt, behind one that failed: a flash asked in it ends it, once - a
    // request that waits for a probe that is away does not turn the attempts into a loop without pauses.
    void flashAskedInTheReconnectPause() {
        Bench bench;   // no probe on USB: every connection attempt fails
        bench.start("RP2350_M33_0", {}, false, true);
        auto const failed = [&] { return bench.said.messagesWith("caught "); };
        CHECK(waitFor([&] { return failed() >= 2; }, 10s), "the attempts fail, one behind a pause");
        auto const before = failed();
        bench.reader->flash();
        CHECK(waitFor([&] { return failed() > before; }, 300ms),
              "a flash asked in the pause: the next attempt at once");
        auto const asked = failed();
        Clock::sleep_for(5s);
        auto const later = failed() - asked;
        CHECK(later >= 3 && later <= 6, "and the attempts behind it a pause apart again");
    }

    void flashSeenByAnotherPrinter() {
        FlashBench bench{"probe_reader_flash_seen"};
        bench.log(2);
        bench.start();
        CHECK(bench.logged(2), "the first printer reads the log");
        Said second;
        auto other = makeReader(second, "RP2350_M33_0", {}, false, bench.hexFile);
        CHECK(waitFor(
                [&] {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    return bench.probe.rttClients() == 2;
                },
                5s),
              "a second printer joins the probe's pump");
        bench.log(1);
        CHECK(bench.logged(3) && logged(second, 1), "both read the log");
        auto const sessions = other->sessionCount();
        CHECK(bench.reader->flashAndWait(20s).has_value(), "the first printer flashes the target");
        CHECK(waitFor(
                [&] {
                    return second.anyMessage(
                      "another client of the probe (\"uc_log_printer\") has flashed the target");
                },
                10s),
              "the second is told that another client has flashed it");
        CHECK(second.anyMessage("flashes the target: the log waits until it is done"),
              "and, before, that it flashes it");
        CHECK(waitFor([&] { return other->sessionCount() > sessions; }, 10s),
              "the second begins a new session, as after a reset from outside");
        bench.log(2);
        CHECK(bench.logged(5, 10s) && logged(second, 3, 10s), "and both log on");
    }

    void flashByAnotherClient() {
        namespace si = mp_units::si;
        using W      = HostWire;
        FlashBench bench{"probe_reader_flash_tool"};
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        auto const sessions = bench.reader->sessionCount();
        // a tool on the same probe flashes a sector through ProbeFlash's FlashRun, and resets nothing: only the end
        // of its flashing tells
        Client tool{bench.probe.control(), "a tool"};
        tool.call(
          W::Attach{.chip = Chip::rp2350, .core = 0, .speedCap = 1000 * si::kilo<si::hertz>});
        auto const                                     begun = tool.call(W::FlashBegin{});
        std::vector<uc_log::printer::HexSegment> const image{
          uc_log::printer::HexSegment{.address = flashAt,
                                      .data
                                      = std::vector<std::byte>(sectorBytes, std::byte{0x77})}
        };
        auto const outcome = FlashRun{tool, begun}.run(image);
        CHECK(!outcome.failure && outcome.ended && outcome.ended->programmed == 1,
              "the tool's flashing");
        CHECK(waitFor(
                [&] {
                    return bench.said.anyMessage(
                      "another client of the probe (\"a tool\") has flashed the target");
                },
                10s),
              "the printer is told");
        CHECK(waitFor([&] { return bench.reader->sessionCount() > sessions; }, 10s),
              "and begins a new session, as after a reset from outside");
        bench.log(1);
        CHECK(bench.logged(2, 10s), "which logs on");
    }

    // Another client's flashing that fails (flashFailed): the flash holds no image, so the printer starts no firmware
    // check and reads nothing until a flashing ends or the target is reset - then a new session.
    void flashFailedByAnotherClient() {
        namespace si = mp_units::si;
        using W      = HostWire;
        FlashBench bench{"probe_reader_flash_failed"};
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        auto const sessions = bench.reader->sessionCount();
        Client     tool{bench.probe.control(), "a tool"};
        tool.call(
          W::Attach{.chip = Chip::rp2350, .core = 0, .speedCap = 1000 * si::kilo<si::hertz>});
        static_cast<void>(tool.call(W::FlashBegin{}));
        // a unit of two sectors: the second stored, the erase begun, then the end asked before anything is verified -
        // the core left halted, so that no boot of its own ends the session
        std::vector<std::byte> const bytes(sectorBytes, std::byte{0x77});
        auto const   crc = uc_log::printer::crc32(std::span<std::byte const>{bytes});
        W::FlashPlan plan{.address = flashAt, .present = 0b11, .crcs = {}};
        plan.crcs.push_back(crc);
        plan.crcs.push_back(crc);
        static_cast<void>(tool.call(plan));
        static_cast<void>(
          tool.call(W::FlashData{.address = flashAt + sectorBytes, .crc = crc, .data = bytes}));
        W::FlashEnded ended = tool.call(W::FlashEnd{.halt = true});
        while(ended.pending) {
            Clock::sleep_for(10ms);
            ended = tool.call(W::FlashEnd{.halt = true});
        }
        CHECK(ended.fault.has_value(), "the tool's flashing ended unverified");
        CHECK(
          waitFor(
            [&] {
                return bench.said.anyMessage(
                  "another client of the probe (\"a tool\") did not finish flashing the target");
            },
            10s),
          "the printer is told");
        std::size_t asked{};
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            asked = bench.probe.requests;
        }
        Clock::sleep_for(3s);
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.requests == asked,
                  "the printer asks the probe nothing about the target meanwhile");
        }
        CHECK(bench.reader->sessionCount() == sessions
                && !bench.said.anyMessage("has flashed the target")
                && !bench.said.anyMessage("has reset the target"),
              "and waits: no new session, no firmware check");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.tell(
              W::SessionEvent{.session = 2, .what = SessionChange::resetEnd, .client = "a tool"});
        }
        CHECK(waitFor(
                [&] {
                    return bench.said.anyMessage(
                      "another client of the probe (\"a tool\") has reset the target behind a "
                      "flashing that failed");
                },
                10s),
              "a reset of another client's ends the wait");
        tool.call(W::Reset{.kind = ResetKind::system, .haltAtVector = false});
        CHECK(waitFor([&] { return bench.reader->sessionCount() > sessions; }, 10s),
              "a new session once the target runs");
        bench.log(1);
        CHECK(bench.logged(2, 10s), "which logs on");
    }

    // Another client's flashing that fails and lets the target run (its FlashEnd does not halt: Wire.hpp
    // flashRunsAfterFailure): the probe tells resetEnd right behind flashFailed, and the printer takes the target up
    // again by itself - a new session, whose firmware check says which image runs. Nobody resets anything.
    void flashFailedLetRunByAnotherClient() {
        namespace si = mp_units::si;
        using W      = HostWire;
        FlashBench bench{"probe_reader_flash_failed_ran"};
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        auto const sessions = bench.reader->sessionCount();
        Client     tool{bench.probe.control(), "a tool"};
        tool.call(
          W::Attach{.chip = Chip::rp2350, .core = 0, .speedCap = 1000 * si::kilo<si::hertz>});
        static_cast<void>(tool.call(W::FlashBegin{}));
        std::vector<std::byte> const bytes(sectorBytes, std::byte{0x77});
        auto const   crc = uc_log::printer::crc32(std::span<std::byte const>{bytes});
        W::FlashPlan plan{.address = flashAt, .present = 0b11, .crcs = {}};
        plan.crcs.push_back(crc);
        plan.crcs.push_back(crc);
        static_cast<void>(tool.call(plan));
        static_cast<void>(
          tool.call(W::FlashData{.address = flashAt + sectorBytes, .crc = crc, .data = bytes}));
        W::FlashEnded ended = tool.call(W::FlashEnd{.halt = false});
        while(ended.pending) {
            Clock::sleep_for(10ms);
            ended = tool.call(W::FlashEnd{.halt = false});
        }
        CHECK(ended.fault.has_value(), "the tool's flashing ended unverified");
        CHECK(waitFor(
                [&] {
                    return bench.said.anyMessage(
                      "another client of the probe (\"a tool\") has reset the target behind a "
                      "flashing that failed");
                },
                10s),
              "the printer is told the target runs again");
        CHECK(waitFor([&] { return bench.reader->sessionCount() > sessions; }, 10s),
              "a new session, without a reset by anybody");
        bench.log(1);
        CHECK(bench.logged(2, 10s), "which logs on");
    }

    // A printer that is stopped while it waits for another client's flashing stops then, not when the wait is over.
    void stopWhileAnotherFlashes() {
        namespace si = mp_units::si;
        using W      = HostWire;
        FlashBench bench{"probe_reader_flash_stop"};
        Client     tool{bench.probe.control(), "a tool"};
        tool.call(
          W::Attach{.chip = Chip::rp2350, .core = 0, .speedCap = 1000 * si::kilo<si::hertz>});
        tool.call(W::FlashBegin{});   // and it does not end
        bench.start();
        CHECK(
          waitFor(
            [&] { return bench.said.anyMessage("keeps the target for another of its clients"); },
            10s),
          "the printer waits for the target");
        auto const from = Clock::now();
        bench.reader.reset();
        CHECK(Clock::now() - from < 5s, "and stops when asked, not when the wait is over");
    }

    // The control socket's requests on this reader: what a client's `wait` and `sample` come to. `between` runs
    // whenever the answer looks whether its client is still there - between two slices of a wait, two looks at a
    // profile.
    template<typename Request,
             typename Between>
    uc_log::printer::control::Answer ask(Bench&    bench,
                                         Request   request,
                                         Between&& between) {
        return uc_log::printer::controlAnswer(
          uc_log::printer::control::Request{std::move(request)},
          uc_log::printer::ControlTarget{.target     = bench.reader.get(),
                                         .unixMicros = [] { return std::int64_t{7}; }},
          [&] {
              between();
              return false;
          });
    }

    void waitByTheProbe() {
        namespace ctl = uc_log::printer::control;
        Bench bench;
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        CHECK(bench.reader->waitsByItself(), "a probe waits by itself, and its reader says so");
        constexpr std::uint32_t at = ramBase + 0x600;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.setWord(at, 7);
            // 25 ms into what the probe's waits look: in the third slice
            bench.probe.changes.push_back({.after = 25ms, .address = at, .value = 9});
        }
        unsigned          lines{1};
        auto const        answer = ask(bench,
                                       ctl::Wait{
                                         .piece     = {.address = at, .size = 4},
                                         .condition = ctl::Condition::changed,
                                         .value     = {},
                                         .mask      = {},
                                         .timeoutMs = 1000
        },
                                       [&] {
                                    bench.log(1);
                                    ++lines;
                                       });
        auto const* const waited = std::get_if<ctl::WaitAnswer>(&answer);
        CHECK(waited != nullptr && waited->hit && waited->first == 7 && waited->last == 9
                && waited->unixUs == 7,
              "a value the firmware changes under the wait: the probe sees it, was and is");
        CHECK(waited != nullptr && waited->waitedUs >= 25'000 && waited->waitedUs < 100'000,
              "when it changed, not when the time was over");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            auto const&                        waits = bench.probe.waits;
            CHECK(waits.size() == 3 && waits[0].what == WaitFor::changed
                    && waits[1].what == WaitFor::notEqual && waits[1].value == 7
                    && waits[2].what == WaitFor::notEqual && waits[0].timeout == Millis{10}
                    && waits[0].address == at && waits[0].size == 4,
                  "asked of the probe in slices: changed, then not the first value");
        }
        CHECK(lines == 3 && bench.logged(lines), "the log between the slices is read");

        auto const        never = ask(bench,
                                      ctl::Wait{
                                        .piece     = {.address = at, .size = 4},
                                        .condition = ctl::Condition::lt,
                                        .value     = 9,
                                        .mask      = 0xFF,
                                        .timeoutMs = 35
        },
                                      [] {});
        auto const* const late  = std::get_if<ctl::WaitAnswer>(&never);
        CHECK(late != nullptr && !late->hit && late->first == 9 && late->last == 9
                && late->waitedUs >= 35'000,
              "a value that does not come: the answer when the time is over");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            auto const&                        waits = bench.probe.waits;
            CHECK(waits.size() >= 7 && waits.back().what == WaitFor::below
                    && waits.back().mask == 0xFF && waits.back().value == 9
                    && waits.back().timeout < Millis{10}
                    && std::ranges::all_of(
                      waits,
                      [](auto const& w) { return w.timeout <= Millis{10}; }),
                  "four slices or more, none longer than ten milliseconds, the last what was left");
        }

        auto const nowhere = ask(bench,
                                 ctl::Wait{
                                   .piece     = {.address = 0x6000'0000, .size = 4},
                                   .condition = ctl::Condition::changed,
                                   .value     = {},
                                   .mask      = {},
                                   .timeoutMs = 10
        },
                                 [] {});
        CHECK(std::holds_alternative<ctl::Error>(nowhere),
              "a value the target does not have: the probe's refusal is the answer");
        bench.log(1);
        CHECK(bench.logged(lines + 1), "and the log goes on");
    }

    void sampleByTheProbe() {
        namespace ctl = uc_log::printer::control;
        Bench bench;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.pcs[0]
              = {0x1000'0100, 0x1000'0201, 0x1000'0200, uc_log::printer::profileNoAddress};
        }
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        unsigned   lines{1};
        auto const answer = ask(bench, ctl::Sample{.cores = {}, .duration = 200ms, .top = 1}, [&] {
            bench.log(2);
            lines += 2;
        });
        auto const* const sampled = std::get_if<ctl::SampleAnswer>(&answer);
        // 200 ms at the fake's 100 samples a millisecond, every fourth without an address
        CHECK(sampled != nullptr && sampled->lasted == 200ms && sampled->unixUs == 7
                && sampled->cores.size() == 1,
              "a sample of the core the printer is attached to, taken by the probe");
        if(sampled != nullptr && sampled->cores.size() == 1) {
            auto const& core = sampled->cores[0];
            CHECK(core.core == 0 && core.samples == 20'000 && core.none == 5000
                    && core.counted == 15'000 && core.uncounted == 0 && core.failed == 0
                    && core.addresses == 2,
                  "the probe's totals, and its blocks' counts added up");
            CHECK(core.counts.size() == 1 && core.counts[0].pc == 0x1000'0200
                    && core.counts[0].count == 10'000,
                  "the address sampled most: with and without its Thumb bit one address");
        }
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            std::uint64_t                      told{};
            for(auto const& [where, count] : bench.probe.profiled) { told += count; }
            CHECK(
              told == 15'000 && bench.probe.profileStarts == 1 && bench.probe.profileStops == 0
                && !bench.probe.profiling() && bench.probe.lastProfileStart.cores == 1
                && bench.probe.lastProfileStart.duration == Millis{200},
              "all the probe told is in the answer; a profile that ends by itself is not stopped");
        }
        CHECK(lines >= 15 && bench.logged(lines), "the log under the profile: every line");
        Clock::sleep_for(100ms);
        CHECK(bench.said.entryCount() == lines, "once");

        // a client that goes while its profile runs: the probe's profile is stopped, the next one is free to start
        bool       gone{};
        auto const cut = uc_log::printer::controlAnswer(
          ctl::Request{
            ctl::Sample{.cores = {0}, .duration = 5000ms, .top = {}}
        },
          uc_log::printer::ControlTarget{.target     = bench.reader.get(),
                                         .unixMicros = [] { return std::int64_t{7}; }},
          [&] { return std::exchange(gone, true); });
        auto const* const part = std::get_if<ctl::SampleAnswer>(&cut);
        CHECK(part != nullptr && part->lasted < 1s && part->cores.size() == 1
                && part->cores[0].samples != 0,
              "what it had when it was stopped");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.profileStops == 1 && !bench.probe.profiling(),
                  "stopped on the probe");
        }

        // a core the chip does not have: the probe's refusal
        auto const refused
          = ask(bench, ctl::Sample{.cores = {5}, .duration = 10ms, .top = {}}, [] {});
        CHECK(std::holds_alternative<ctl::Error>(refused),
              "a core the probe does not know: refused");
        bench.log(1);
        CHECK(bench.logged(lines + 1), "and the log goes on");
    }

    void unknownChip() {
        Bench bench;
        bench.start("ATSAMD21G18A");
        CHECK(waitFor(
                [&] {
                    return bench.said.anyMessage(
                      "knows no chip for the device name 'ATSAMD21G18A'");
                },
                5s),
              "a device name no probe knows: said, by name");
    }

    // A printer started after one that stopped goes on from the place in the file beside the log: nothing twice.
    void placeKeptInAFile() {
        auto const dir = std::filesystem::temp_directory_path()
                       / ("uc_log_probe_reader_place_" + std::to_string(::getpid()));
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        auto const file = dir / "probe_place";
        Bench      bench;
        bench.log(3);
        bench.start("RP2350_M33_0", uc_log::printer::ReaderOptions{.placeFile = file});
        CHECK(bench.logged(3), "three lines");
        CHECK(waitFor([&] { return std::filesystem::exists(file); }, 4s), "the place in the file");
        bench.log(1);
        CHECK(bench.logged(4), "one more");
        bench.reader.reset();
        bench.log(2);
        Said next;
        auto again = makeReader(next,
                                "RP2350_M33_0",
                                uc_log::printer::ReaderOptions{.placeFile = file},
                                false);
        CHECK(logged(next, 2), "the next printer gets what came since");
        Clock::sleep_for(200ms);
        CHECK(next.entryCount() == 2, "and nothing the printer before had");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.rttResumes != 0, "at the place in the file");
        }
        CHECK(!next.anyMessage("new place") && !next.anyMessage("lost"), "nothing to say about it");
        again.reset();
        std::filesystem::remove_all(dir);
    }

    // The printer goes on through another backend: its place is closed at the probe, which would read the rings on for
    // it beside the reader that follows, and the file is gone - coming back later begins at a new place, with nothing
    // said lost. (The printer's own end keeps both: placeKeptInAFile.)
    void placeClosedByLeaving() {
        auto const dir = std::filesystem::temp_directory_path()
                       / ("uc_log_probe_reader_leave_" + std::to_string(::getpid()));
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        auto const file = dir / "probe_place";
        Bench      bench;
        bench.log(3);
        bench.start("RP2350_M33_0", uc_log::printer::ReaderOptions{.placeFile = file});
        CHECK(bench.logged(3), "three lines");
        CHECK(waitFor([&] { return std::filesystem::exists(file); }, 4s), "the place in the file");
        bench.reader->leave();
        CHECK(!std::filesystem::exists(file), "the file is gone with the place");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.placeCloses == 1, "closed at the probe");
        }
        bench.reader.reset();
        Said next;
        auto again = makeReader(next,
                                "RP2350_M33_0",
                                uc_log::printer::ReaderOptions{.placeFile = file},
                                false);
        CHECK(waitFor([&] { return again->sessionCount() != 0; }, 4s), "back on the probe");
        bench.log(1);
        CHECK(logged(next, 1), "the log goes on");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.rttResumes == 0, "at a new place");
        }
        CHECK(!next.anyMessage("lost"), "nothing said lost");
        again.reset();
        std::filesystem::remove_all(dir);
    }

    // A flashing ends in a reset of the target: the place in the file goes on across it, the printer's own and another
    // client's - a printer that stopped behind them is followed by one that gets what came since, nothing twice and
    // nothing said lost.
    void placeKeptAcrossAFlash() {
        auto const dir = std::filesystem::temp_directory_path()
                       / ("uc_log_probe_reader_place_flash_" + std::to_string(::getpid()));
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        auto const file = dir / "probe_place";
        FlashBench bench{"probe_reader_place_flash"};
        bench.log(2);
        bench.start("RP2350_M33_0", uc_log::printer::ReaderOptions{.placeFile = file});
        CHECK(bench.logged(2), "two lines");
        auto const sessions = bench.reader->sessionCount();
        CHECK(bench.reader->flashAndWait(20s).has_value(), "the printer flashes the target");
        CHECK(waitFor([&] { return bench.reader->sessionCount() > sessions; }, 10s),
              "a new session behind its flashing's reset");
        bench.log(2);
        CHECK(bench.logged(4, 20s), "and the log goes on");
        // another client's flashing: the printer's source ends, and the next one names the place it had
        auto const before = bench.reader->sessionCount();
        {
            namespace si = mp_units::si;
            using W      = HostWire;
            Client tool{bench.probe.control(), "a tool"};
            tool.call(
              W::Attach{.chip = Chip::rp2350, .core = 0, .speedCap = 1000 * si::kilo<si::hertz>});
            tool.call(W::FlashBegin{});
            tool.call(W::FlashEnd{});
        }
        CHECK(waitFor([&] { return bench.reader->sessionCount() > before; }, 10s),
              "a new session behind another client's flashing");
        bench.log(2);
        CHECK(bench.logged(6, 20s), "and the log goes on again");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.rttResumes != 0, "at the place it had");
        }
        bench.reader.reset();
        bench.log(2);
        Said next;
        auto again = makeReader(next,
                                "RP2350_M33_0",
                                uc_log::printer::ReaderOptions{.placeFile = file},
                                false,
                                bench.hexFile);
        CHECK(logged(next, 2), "the next printer gets what came since");
        Clock::sleep_for(200ms);
        CHECK(next.entryCount() == 2, "and nothing the printer before had");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.rttResumes != 0, "at the place in the file");
        }
        CHECK(!next.anyMessage("new place") && !next.anyMessage("lost")
                && !next.anyMessage("started again"),
              "nothing to say about it");
        if(next.entryCount() != 2) { next.dump(); }
        again.reset();
        std::filesystem::remove_all(dir);
    }

    // The place in the file moves only once the log file has the lines: not while their write waits or has failed. The
    // probe is told on receipt all the same (O18: a log file written late must not hold its stream).
    void placeBehindTheLogFile() {
        auto const dir = std::filesystem::temp_directory_path()
                       / ("uc_log_probe_reader_written_" + std::to_string(::getpid()));
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        auto const file = dir / "probe_place";
        using Written   = std::function<void(std::optional<uc_log::printer::WrittenLog> const&)>;
        std::mutex           heldMutex;
        std::vector<Written> held;   // what the log file has not written yet
        auto const           take = [&] {
            std::scoped_lock<std::mutex> const lock{heldMutex};
            return std::exchange(held, {});
        };
        auto const acknowledged = [](Bench& b) {
            std::scoped_lock<std::mutex> const lock{b.probe.mutex};
            return b.probe.acknowledgements;
        };
        Bench bench;
        bench.said.afterWritten = [&](Written then) {
            std::scoped_lock<std::mutex> const lock{heldMutex};
            held.push_back(std::move(then));
        };
        bench.log(3);
        bench.start("RP2350_M33_0", uc_log::printer::ReaderOptions{.placeFile = file});
        CHECK(bench.logged(3), "three lines");
        Clock::sleep_for(300ms);
        // (the place is there since the session began, in front of the lines)
        auto const covers = [&file] {
            std::ifstream in{file};
            auto const    place = uc_log::probe::placeFile::parse(
              std::string{std::istreambuf_iterator<char>{in}, {}});
            return place && place->had && !place->handed.empty() && place->handed[0] == 12;
        };
        CHECK(std::filesystem::exists(file) && !covers() && acknowledged(bench) != 0,
              "lines whose write waits: the place does not cover them, the probe is told that the "
              "printer has them");
        for(auto& then : take()) { then(std::nullopt); }
        Clock::sleep_for(300ms);
        CHECK(!covers(), "a write that failed: it does not either");
        auto later = take();
        CHECK(!later.empty(), "the place is offered again");
        for(auto& then : later) { then(uc_log::printer::WrittenLog{}); }
        later.clear();
        CHECK(waitFor(covers, 4s), "once they are written: the place behind them");
        bench.reader.reset();
        std::filesystem::remove_all(dir);
    }

    // A printer killed with lines it had received and not written - some of them rows of its log file already -: the
    // next one writes the others, once, with the strings of the image they came from, and goes on with what the probe
    // read since. Nothing is said lost. The target booted meanwhile, or was flashed with another image: the old
    // image's last lines, which only the probe has, come with the old strings too - or, where there is no copy of
    // them, not at all, and that is said.
    void killedPrinter() {
        enum class Since { nothing, acksLost, boot, image, imageWithoutCopy, boots };
        constexpr std::uint64_t first{0x1111'2222'3333'4444U};   // the images' build ids
        constexpr std::uint64_t second{0x5555'6666'7777'8888U};
        for(auto const since : {Since::nothing,
                                Since::acksLost,
                                Since::boot,
                                Since::image,
                                Since::imageWithoutCopy,
                                Since::boots})
        {
            // the boots since: the last one runs
            auto const boots = [&]() -> std::vector<std::uint64_t> {
                switch(since) {
                case Since::nothing:
                case Since::acksLost:         return {};
                case Since::boot:             return {first};
                case Since::image:
                case Since::imageWithoutCopy: return {second};
                case Since::boots:            return {first, first, second, second};
                }
                return {};
            }();
            auto const dir = std::filesystem::temp_directory_path()
                           / ("uc_log_probe_reader_killed_" + std::to_string(::getpid()));
            std::filesystem::remove_all(dir);
            std::filesystem::create_directories(dir);
            auto const  file = dir / "probe_place";
            auto const  log  = dir / "killed.rttlog";
            std::string header
              = "recv_time_utc,channel,file,line,function,level,uc_time,message,module\n";
            {
                std::ofstream out{log};
                out << header;
            }
            Bench bench;
            {
                std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                bench.rtt.reinit(epochAt, first);
            }
            bench.said.catalog      = "the first image";
            bench.said.afterWritten = [](auto const&) {};   // the merge holds every line
            bench.said.writeAll     = [&] {
                return std::optional{
                  uc_log::printer::WrittenLog{.file = log, .size = header.size(), .ahead = {}}
                };
            };
            bench.start("RP2350_M33_0", uc_log::printer::ReaderOptions{.placeFile = file}, true);
            CHECK(waitFor([&] { return std::filesystem::exists(file); }, 4s), "the place is kept");
            {
                std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                bench.probe.losesAcks = since == Since::acksLost;
            }
            bench.log(5);
            CHECK(bench.logged(5), "five lines received, none of them in front of a place");
            Clock::sleep_for(100ms);
            {
                std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                bench.probe.gone = true;
            }
            CHECK(
              waitFor(
                [&] {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    return bench.probe.rttClients() == 0
                        && (bench.probe.blocksKept() == 0) == (since != Since::acksLost);
                },
                5s),
              "the printer is gone, the probe keeps none of its lines - or all, where it did not "
              "hear that the printer had them");
            bench.reader.reset();
            {   // two of them were rows already, the write of a third broke off
                std::ofstream out{log, std::ios::app};
                out << "t,0,f,1,f,info,0,a line,m\nt,0,f,1,f,info,0,a line,m\nt,0,f,1,f,in";
            }
            {
                std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                bench.rtt.produce(0, frame(0));   // and two the probe reads for it
                bench.rtt.produce(0, frame(0));
                static_cast<void>(bench.probe.pumpOnce());
                for(auto const build : boots) {
                    bench.rtt.reinit(epochAt, build);
                    bench.rtt.produce(0, frame(0));
                    static_cast<void>(bench.probe.pumpOnce());
                    CHECK(bench.probe.beginForAway(), "the probe reads the next boot for it");
                    static_cast<void>(bench.probe.pumpOnce());
                }
                bench.probe.losesAcks = false;
                bench.probe.gone      = false;
            }
            bool const another = !boots.empty() && boots.back() == second;
            if(since == Since::imageWithoutCopy) {
                for(auto const& e : std::filesystem::directory_iterator{dir}) {
                    if(e.path().filename().string().contains(".strings.")) {
                        std::ofstream out{e.path()};
                        out << "not that catalog";
                    }
                }
            }
            Said next;
            next.catalog = another ? "the second image" : "the first image";
            auto again   = makeReader(next,
                                      "RP2350_M33_0",
                                      uc_log::printer::ReaderOptions{.placeFile = file},
                                      true);
            std::vector<std::string> expected(since == Since::imageWithoutCopy ? 0 : 5,
                                              "the first image");
            for(auto const build : boots) {
                expected.emplace_back(build == first ? "the first image" : "the second image");
            }
            static_cast<void>(logged(next, expected.size(), 10s));
            Clock::sleep_for(500ms);
            bool right{};
            {
                std::scoped_lock<std::mutex> const lock{next.mutex};
                right = next.entries == expected;
            }
            CHECK(right, "the three lines not in its log file, the two the probe has, the boots'");
            if(since == Since::imageWithoutCopy) {
                CHECK(next.messagesWith("they are another image's") == 1
                        && next.messagesWith("there is no copy of that image's strings") == 1,
                      "what is left out is said: the journal's and the probe's");
            } else {
                CHECK(next.messagesWith("the printer before this one was killed: 3 lines") == 1,
                      "said what it wrote for the killed one");
                CHECK(!next.anyMessage("ended without writing") && !next.anyMessage("lost")
                        && !next.anyMessage("left out"),
                      "nothing lost");
            }
            if(!right) { next.dump(); }
            again.reset();
            CHECK(std::filesystem::file_size(log)
                    == header.size() + (2 * std::string_view{"t,0,f,1,f,info,0,a line,m\n"}.size()),
                  "the row that broke off is taken out of the killed printer's log file");
            std::filesystem::remove_all(dir);
        }
    }

    // A record a block cut, whose rest does not come although the probe says more of the ring is to come: the record
    // waits for RttChannel::moreTimeout, not for good. Then its head is said and dropped and the log goes on. (Held for
    // good - and the probe's stream with it, while it was told only what was in the log file - a probe whose pump
    // waited for stream room while the printer waited for the record's rest stood still until the printer was
    // restarted; the probe is told on receipt now.)
    void cutRecordWithoutItsRest() {
        auto const dir = std::filesystem::temp_directory_path()
                       / ("uc_log_probe_reader_cut_" + std::to_string(::getpid()));
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        auto const acknowledged = [](Bench& b) {
            std::scoped_lock<std::mutex> const lock{b.probe.mutex};
            return b.probe.acknowledgements;
        };
        Bench bench;
        bench.log(1);
        bench.start("RP2350_M33_0",
                    uc_log::printer::ReaderOptions{.placeFile = dir / "probe_place"});
        CHECK(bench.logged(1), "a line");
        CHECK(waitFor([&] { return acknowledged(bench) != 0; }, 4s), "its block acknowledged");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.passesAWork = 0;   // from here the probe's passes are this test's
            bench.probe.passMost    = 6;   // a line and the first two bytes of the next
            for(unsigned i = 0; i != 3; ++i) { bench.rtt.produce(0, frame(0)); }
            static_cast<void>(bench.probe.pumpOnce());
        }
        CHECK(bench.logged(2), "the whole line of the cut block");
        Clock::sleep_for(500ms);
        Clock::sleep_for(uc_log::printer::RttChannel::moreTimeout - 1500ms);
        CHECK(!bench.said.anyMessage("resync") && !bench.said.anyMessage("stuck frame"),
              "more of the ring is to come: the cut record waits");
        CHECK(acknowledged(bench) != 0, "the probe told of its block all the same");
        CHECK(waitFor([&] { return bench.said.anyMessage("stuck frame"); }, 4s),
              "not for good: said as stuck");
        CHECK(bench.said.anyMessage("although more of its ring was to come"),
              "with what it had waited for");
        // the rest comes after all: no line of it, and the log goes on behind it
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.passMost    = Limit::rttData;
            bench.probe.passesAWork = 16;
            bench.rtt.produce(0, frame(0));
            static_cast<void>(bench.probe.pumpOnce());
        }
        CHECK(bench.logged(4), "the record behind the cut one and the next one written");
        Clock::sleep_for(300ms);
        CHECK(bench.said.entryCount() == 4, "the cut record itself is no line");
        bench.reader.reset();
        std::filesystem::remove_all(dir);
    }

    // The same record where a boot comes instead of its rest, after more than a frame's time: cut off by the reset, and
    // said as that - no frame that stuck.
    void cutRecordThenABoot() {
        Bench bench;
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a line");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.passesAWork = 0;   // from here the probe's passes are this test's
            bench.probe.passMost    = 6;   // a line and the first two bytes of the next
            for(unsigned i = 0; i != 3; ++i) { bench.rtt.produce(0, frame(0)); }
            static_cast<void>(bench.probe.pumpOnce());
        }
        CHECK(bench.logged(2), "the whole line of the cut block");
        Clock::sleep_for(3 * uc_log::printer::RttChannel::frameTimeout);
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.passMost    = Limit::rttData;
            bench.probe.passesAWork = 16;
            bench.rtt.reinit(epochAt);
            bench.rtt.produce(0, frame(0));
            static_cast<void>(bench.probe.pumpOnce());
        }
        CHECK(bench.logged(3), "the new boot's line");
        CHECK(bench.said.anyMessage("cut off by the reset"), "what the reset cut is said as that");
        CHECK(!bench.said.anyMessage("stuck frame") && !bench.said.anyMessage("resync"),
              "and not as a frame that stuck");
    }

    // A probe that started again: said once, and the log goes on.
    void probeRestarted() {
        Bench bench;
        bench.log(3);
        bench.start();
        CHECK(bench.logged(3), "three lines");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.restart();
        }
        bench.log(2);
        CHECK(bench.logged(5), "the log goes on after the probe started again");
        std::size_t said{};
        {
            std::scoped_lock<std::mutex> const lock{bench.said.mutex};
            said = static_cast<std::size_t>(
              std::ranges::count_if(bench.said.messages, [](std::string const& m) {
                  return m.contains("the probe started again");
              }));
        }
        CHECK(said == 1, "said once, with the cause");
        CHECK(bench.said.messagesWith("the probe restarted 0 ms ago: a restart it was asked for")
                == 1,
              "and why: once too");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.runStart = {.by       = StartedBy::watchdog,
                                    .before   = RunEnded::fault,
                                    .failures = 1,
                                    .core     = 1,
                                    .pc       = 0x1002'0000,
                                    .code     = 0x0000'8200,
                                    .part     = {},
                                    .lasted   = {}};
            bench.probe.restart();
        }
        bench.log(1);
        CHECK(bench.logged(6), "and goes on after it failed");
        // mutation: the transport does not hand the Welcome's start on (the user sees a gap, no cause)
        CHECK(bench.said.messagesWith(
                "a fault in its own firmware (CFSR 0x00008200 at pc 0x10020000 on "
                "core 1), started again by its watchdog")
                == 1,
              "a probe whose own firmware failed: said, with the place");
    }

    // The probe's own health is asked every 30 s, and only what is wrong is said.
    void probeHealthSaid() {
        Bench bench;
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        CHECK(waitFor(
                [&] {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    return bench.probe.healthRequests == 1;
                },
                10s),
              "the probe's health is asked");
        CHECK(!bench.said.anyMessage("repeated bursts"), "nothing wrong: nothing said");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.health.burstsTimedOut = 2;
        }
        CHECK(
          waitFor(
            [&] { return bench.said.anyMessage("the probe repeated bursts on the debug wires"); },
            60s),
          "bursts that timed out: said at the next look");
        std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
        CHECKF(bench.probe.healthRequests <= 3,
               "asked every 30 s only (%u)",
               bench.probe.healthRequests);
    }

    // The target's ring filled while the probe could not read: the log says whose fault it is, once in a while.
    void heldByTheProbe() {
        Bench bench;
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        auto const held = [&](std::chrono::milliseconds length) {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.pumpWasHeld(
              {.length = length, .times = 1, .ring = 0, .waiting = 1020, .size = 1024});
        };
        held(300ms);
        CHECK(
          waitFor(
            [&] { return bench.said.anyMessage("the probe could not read the target for 300 ms"); },
            5s),
          "said, with how long");
        held(100ms);
        held(200ms);
        bench.log(1);
        CHECK(bench.logged(2), "the log goes on");
        CHECK(bench.said.messagesWith("the probe could not read the target") == 1,
              "more of it at once: kept for the next message");
        // mutation: said only with a further stretch - a flood that ends within the ten seconds is told of by halves
        CHECK(waitFor(
                [&] {
                    return bench.said.anyMessage(
                      "the probe could not read the target for 300 ms (2 times)");
                },
                12s),
              "said together, ten seconds later, whether or not more comes");
        held(400ms);
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.pumpWasHeld(
              {.length = 30ms, .times = 1, .ring = 1, .waiting = 200, .size = 1024});
        }
        CHECK(waitFor(
                [&] {
                    return bench.said.anyMessage(
                      "the probe could not read the target for 430 ms (2 times)");
                },
                12s),
              "and what comes behind that");
        CHECK(bench.said.messagesWith("Up ring 0 had 1020 of 1024 B waiting") == 3,
              "by the ring that was fullest, not the last");
        // ... or the printer's session ends in them
        held(60ms);
        Clock::sleep_for(1s);
        CHECK(!bench.said.anyMessage("the target for 60 ms"), "not said yet");
        bench.reader.reset();
        CHECK(bench.said.anyMessage("the target for 60 ms"), "said where the log ends");
    }

    // A restart the probe was asked for (an update, a Reboot) hands out every block it read before
    // its ProbeRestart, and the connection ends right behind it. The printer hands all of them to the decoder before
    // the session ends - before, its next read found the connection closed and took that pass's blocks with it -
    // and the next run is said as one that lost nothing: the log goes on from the target's rings, every line once.
    void probeRestartHandsEverything() {
        Bench bench;
        bench.log(3);
        bench.start();
        CHECK(bench.logged(3), "three lines");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            for(unsigned i = 0; i != 7; ++i) { bench.rtt.produce(0, frame(0)); }
            bench.probe.leave(uc_log::probe::Restart::asked);
        }
        CHECK(
          waitFor([&] { return bench.said.anyMessage("the probe restarts, asked by a client"); },
                  5s),
          "the restart is told");
        CHECK(bench.logged(10, 5s), "every line the probe read before it went");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.restart();
        }
        bench.log(2);
        CHECK(bench.logged(12, 10s), "the log goes on in the new run");
        CHECK(
          waitFor([&] { return bench.said.anyMessage("it had handed everything it read"); }, 5s),
          "the new run said as one that lost nothing");
        CHECK(!bench.said.anyMessage("did not have yet is lost"), "no loss said");
    }

    // ---- the probe's freeings of a stuck target, and what a boot count the next boot finds lost is named by
    // the logged count's word, its check behind it: right behind the epoch, as in an image (detail/RttEpoch.hpp)
    constexpr std::uint32_t countAt = epochAt + uc_log::Detail::loggedBootsOffset;

    // The image's count of boots that logged at `count`, by the boot of epoch half `mark`; `lost`: the boot found the
    // count not kept and started it again (detail/RttEpoch.hpp: the check word with restartMark). Under the probe's
    // mutex.
    void setCount(Bench&        bench,
                  std::uint32_t count,
                  std::uint32_t mark,
                  bool          lost) {
        auto const logged = (count << 16U) | mark;
        bench.memory.put32(countAt, logged);
        bench.memory.put32(countAt + 4, lost ? ~logged ^ uc_log::Detail::restartMark : ~logged);
    }

    constexpr std::string_view freedByDebugReset{
      "freed the target's stuck bus by a debug reset (CDBGRSTREQ: the chip reset)"};
    constexpr std::string_view lostByDebugReset{
      "the target's RAM was not kept: the probe reset the chip to free its stuck bus (a debug "
      "reset)"};

    bool restartsAre(Bench&                          bench,
                     std::vector<std::string> const& expected) {
        bool const ok
          = waitFor([&] { return bench.said.restartsSaid().size() >= expected.size(); }, 10s)
         && bench.said.restartsSaid() == expected;
        if(!ok) {
            for(auto const& r : bench.said.restartsSaid()) {
                std::printf("    restart: %s\n", r.c_str());
            }
            bench.said.dump();
        }
        return ok;
    }

    // While the target is stuck the printer's attaches fail: it has no stream, and connects again every second.
    void freedWithoutAStream() {
        Bench bench;
        bench.countAt = countAt;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            setCount(bench, 7, 2, false);
            bench.probe.attachFails = Failure::protocol;   // a port out of step: the stall's attach
        }
        bench.log(1);
        bench.start();
        CHECK(waitFor(
                [&] {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    return bench.probe.attaches >= 3;
                },
                10s),
              "the printer's attaches fail, again and again");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.rttOpens == 0, "no RTT: no stream that could tell anything");
            // the probe frees the target by a debug reset; its boot finds the count of boots that logged lost
            bench.probe.uptime = ProbeTime{5'000'000};
            bench.probe.freed
              = Freeing{.number = 1, .step = FreeStep::debugReset, .at = ProbeTime{4'750'000}};
            setCount(bench, 1, 4, true);
            bench.probe.attachFails.reset();
        }
        CHECK(bench.logged(1, 10s), "the log is back");
        // mutation: the transport does not hand the Welcome on (nothing said)
        CHECK(waitFor([&] { return bench.said.anyMessage(freedByDebugReset); }, 5s),
              "the probe's freeing is said, at the first connection behind it");
        CHECK(bench.said.anyMessage(fmt::format("⚠ the probe {} 0.250 s ago", freedByDebugReset)),
              "as news, with how long ago");
        // mutation: the cause not handed to the boot count (the RAM's loss named as anything's); the row as a download's
        CHECK(restartsAre(bench, {std::string{lostByDebugReset}}),
              "the boot count's restart names the probe's reset, not a download");
        CHECK(!bench.said.anyMessage("the printer's download"), "nobody downloaded anything");
        auto const sessions = bench.reader->sessionCount();
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe
              .coreReset();   // a new session, a new connection: the same freeing in its Welcome
        }
        CHECK(waitFor([&] { return bench.reader->sessionCount() > sessions; }, 5s),
              "a new connection");
        // mutation: no account of the freeings said across connections
        CHECK(bench.said.messagesWith(freedByDebugReset) == 1, "said once");
        {
            // the probe starts again (a new run) and frees the target again: its first freeing again, a new one
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.restart();
            bench.probe.uptime = ProbeTime{3'000'000};
            bench.probe.freed
              = Freeing{.number = 1, .step = FreeStep::debugReset, .at = ProbeTime{2'000'000}};
        }
        // mutation: a freeing of another run of the probe taken for one said already
        CHECK(waitFor([&] { return bench.said.messagesWith(freedByDebugReset) == 2; }, 10s),
              "the new run's freeing said too");
        CHECK(bench.said.anyMessage(fmt::format("⚠ the probe {} 1.000 s ago", freedByDebugReset)),
              "as news of the probe this printer knows");
    }

    // The printer reads the log through the probe's stream when the probe frees the target: the boot ends the
    // session, and the next connection's Welcome tells why.
    void freedWhileReading() {
        Bench bench;
        bench.countAt = countAt;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            setCount(bench, 7, 2, false);
        }
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs, the probe's pump reads");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.uptime = ProbeTime{9'000'000};
            bench.probe.freed
              = Freeing{.number = 1, .step = FreeStep::resetLine, .at = ProbeTime{8'000'000}};
            bench.rtt.reinit(epochAt);   // the chip's reset: a new boot
            setCount(bench,
                     1,
                     4,
                     true);   // (the mark: any - the check word says the count restarted)
            bench.rtt.produce(0, frame(0));
        }
        CHECK(bench.logged(2, 10s), "the new boot's line");
        CHECK(waitFor(
                [&] {
                    return bench.said.anyMessage(
                      "freed the target's stuck bus by its reset line (the debug "
                      "reset did not: the chip reset) 1.000 s ago");
                },
                5s),
              "the freeing said");
        CHECK(restartsAre(
                bench,
                {"the target's RAM was not kept: the probe reset the chip to free its stuck bus "
                 "(its reset line)"}),
              "and named as what lost the count");
    }

    // A freeing before this printer looked at the probe: said as history, and the cause of nothing it finds.
    void freedBeforeThePrinter() {
        Bench bench;
        bench.countAt = countAt;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.uptime = ProbeTime{60'000'000};
            bench.probe.freed
              = Freeing{.number = 2, .step = FreeStep::debugReset, .at = ProbeTime{30'000'000}};
            setCount(bench, 3, 6, true);
        }
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        CHECK(waitFor(
                [&] {
                    return bench.said.anyMessage(
                      fmt::format("the probe {} 30.000 s before this printer connected",
                                  freedByDebugReset));
                },
                5s),
              "the freeing said as history");
        // mutation: a freeing before the printer taken as the cause
        CHECK(restartsAre(
                bench,
                {"the target's RAM was not kept (a watchdog reboot, a power-on, a download by "
                 "another tool)"}),
              "the count's loss not blamed on it");
    }

    // A freeing that did not free the target: said, the cause of nothing; the next one that did is.
    void notFreed() {
        Bench bench;
        bench.countAt = countAt;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            setCount(bench, 7, 2, false);
            bench.probe.attachFails = Failure::wait;
        }
        bench.log(1);
        bench.start();
        CHECK(waitFor(
                [&] {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    return bench.probe.attaches >= 2;
                },
                10s),
              "attaches fail");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.uptime = ProbeTime{2'000'000};
            bench.probe.freed
              = Freeing{.number = 1, .step = FreeStep::notFreed, .at = ProbeTime{2'000'000}};
        }
        CHECK(waitFor([&] { return bench.said.anyMessage("could not free it"); }, 5s),
              "a freeing that did not free the target, said");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.uptime = ProbeTime{12'500'000};
            bench.probe.freed
              = Freeing{.number = 3, .step = FreeStep::debugReset, .at = ProbeTime{12'000'000}};
            setCount(bench, 1, 4, true);
            bench.probe.attachFails.reset();
        }
        CHECK(bench.logged(1, 10s), "the log is back");
        CHECK(
          waitFor(
            [&] { return bench.said.anyMessage("(2 freeings since this printer's last look)"); },
            5s),
          "the one that freed it said, and that there was one more");
        CHECK(restartsAre(bench, {std::string{lostByDebugReset}}), "named as what lost the count");
        CHECK(bench.said.messagesWith("could not free it") == 1, "the one that did not, said once");
    }

    // The printer's own resets: through the reset line an RP2350 does not keep its RAM - named as that.
    void lostByThePrintersReset() {
        Bench bench;
        bench.countAt = countAt;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            setCount(bench, 7, 2, false);
            bench.probe.onReset = [&bench](HostWire::Reset const& reset) {
                if(reset.kind == ResetKind::line) { setCount(bench, 1, 4, true); }
            };
        }
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        CHECK(bench.reader->resetAndWait(10s).has_value(), "a reset by SYSRESETREQ");
        bench.log(1);
        CHECK(bench.logged(2), "which logs; the count was kept");
        CHECK(bench.reader->resetAndWait(10s, {}, true).has_value(),
              "a reset through the reset line");
        bench.log(1);
        CHECK(bench.logged(3), "which logs");
        // mutation: the printer's reset not named (the row said "download" before)
        CHECK(restartsAre(
                bench,
                {"the target's RAM was not kept: the printer reset the chip through its reset "
                 "line"}),
              "the count's restart named by the printer's own reset");
    }

    // A boot of the target (the RTT block new, the epoch moved, the count moved by the boot's first record - marked
    // with its epoch half, detail/RttEpoch.hpp) that logs `lines`. Under the probe's mutex.
    void bootAndLog(Bench&        bench,
                    std::uint32_t count,
                    unsigned      lines) {
        bench.rtt.reinit(epochAt);
        setCount(bench, count, bench.memory.get32(epochAt) & 0xFFFFU, false);
        for(unsigned i = 0; i != lines; ++i) { bench.rtt.produce(0, frame(0)); }
    }

    // The printer away while the probe reads its place on through two boots (each session begun by the probe itself,
    // as for a firmware that resets itself and announces it; the same happens behind a reset's pause, where the probe
    // hands the boot's lines out late): back, the reader gets the kept boots' lines while the target's count is
    // already the newest boot's. Every boot is read - none may be said to have passed unread (a count read with the
    // first bytes is a later boot's: taken as the read boot's own, it said "1 boot passed unread").
    void keptBootsNotUnread() {
        Bench bench;
        bench.countAt = countAt;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.memory.put32(epochAt, 2);
            setCount(bench, 7, 2, false);
        }
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.gone = true;
        }
        CHECK(waitFor(
                [&] {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    return bench.probe.rttClients() == 0;
                },
                5s),
              "the reader's connection is gone, with RTT open");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.rtt.produce(0, frame(0));   // the old boot's last lines
            bench.rtt.produce(0, frame(0));
            static_cast<void>(bench.probe.pumpOnce());
            for(unsigned boot = 0; boot != 2; ++boot) {
                bootAndLog(bench, 8 + boot, 3);
                static_cast<void>(bench.probe.pumpOnce());   // the boot ends the session
                CHECK(bench.probe.beginForAway(), "the probe begins the next session itself");
                static_cast<void>(bench.probe.pumpOnce());
            }
            bench.probe.gone = false;
        }
        CHECK(exactly(bench, 9), "back, every line of every boot once");
        CHECK(!bench.said.anyMessage("passed unread"), "no boot said to have passed unread");
        if(bench.said.anyMessage("passed unread")) { bench.said.dump(); }

        // a boot that really passed unread: it logged, and the next one re-initialised its block before anything read
        // it (nobody reads: no client, the probe not reading for one) - said, exactly one
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.gone = true;
        }
        CHECK(waitFor(
                [&] {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    return bench.probe.rttClients() == 0;
                },
                5s),
              "gone again");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bootAndLog(bench, 10, 3);
            static_cast<void>(
              bench.probe.pumpOnce());   // the boot ends the session; nothing begins the next
            bootAndLog(bench, 11, 1);
            bench.probe.gone = false;
        }
        CHECK(waitFor([&] { return bench.said.anyMessage("passed unread"); }, 10s),
              "the boot nobody read is said");
        CHECK(bench.said.messagesWith("1 boot passed unread (boots that logged 9 -> 10)") == 1,
              "exactly that one");
        if(bench.said.messagesWith("1 boot passed unread (boots that logged 9 -> 10)") != 1) {
            bench.said.dump();
        }
    }

    // The printer away while the probe reads on for it through boots, and one boot nobody read in between (the probe
    // read for nobody then): every read late - the count read with each boot's bytes is the newest boot's -, the boot
    // that passed unread is said when the boot behind it is read, from and to its own (they come from the words as
    // each session began, RttSession::boots). Guessed from the count read late, it was said a boot later, 13 -> 14.
    void lateUnreadSaidExactly() {
        Bench bench;
        bench.countAt = countAt;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.memory.put32(epochAt, 2);
            setCount(bench, 11, 2, false);
        }
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.gone = true;
        }
        CHECK(waitFor(
                [&] {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    return bench.probe.rttClients() == 0;
                },
                5s),
              "the reader's connection is gone, with RTT open");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bootAndLog(bench, 12, 2);
            static_cast<void>(bench.probe.pumpOnce());   // the boot ends the session
            CHECK(bench.probe.beginForAway(), "the probe begins boot 12's session");
            static_cast<void>(bench.probe.pumpOnce());
            bootAndLog(bench, 13, 2);
            static_cast<void>(
              bench.probe.pumpOnce());   // boot 12's session ends; nothing begins boot 13's
            bootAndLog(bench, 14, 2);
            CHECK(bench.probe.beginForAway(), "the probe begins boot 14's session");
            static_cast<void>(bench.probe.pumpOnce());
            bootAndLog(bench, 15, 2);
            static_cast<void>(bench.probe.pumpOnce());
            CHECK(bench.probe.beginForAway(), "and boot 15's");
            static_cast<void>(bench.probe.pumpOnce());
            bench.probe.gone = false;
        }
        CHECK(bench.logged(7, 10s), "back: boot 12's, 14's and 15's lines");
        CHECK(waitFor([&] { return bench.said.anyMessage("passed unread"); }, 10s),
              "the boot nobody read is said");
        Clock::sleep_for(500ms);
        CHECK(bench.said.messagesWith("passed unread") == 1
                && bench.said.messagesWith("1 boot passed unread (boots that logged 12 -> 13)")
                     == 1,
              "boot 13, exactly, once");
        if(bench.said.messagesWith("1 boot passed unread (boots that logged 12 -> 13)") != 1) {
            bench.said.dump();
        }
    }

    // Boots that passed while no printer was there: the next one says how many, exactly and once, as a printer that was
    // away does - whether the one before was killed or ended, whether the probe has the place still, read some of the
    // boots or none, whatever image was flashed meanwhile -, and nothing where none passed. Where the target's RAM was
    // not kept the count says nothing: that is said. Not from the place of another probe.
    void bootsBetweenPrinters() {
        enum class Since {
            none,     // killed, the target logs on in the same boot
            killed,   // two boots, then the one that runs
            ended,    // the same behind a printer that ended
            someRead,   // the probe read the first of them for the printer, then no more until the one that runs
            someTaken,   // ... and a printer took that one, killed before it had written anything
            runningTaken,   // a printer killed the same way took the boot that runs: the gap is in its journal
            probeGone,   // the probe started again: it has no place
            image,       // flashed with another image in front of the one that runs
            replaced,   // the next printer resets the target before it reads anything: that boot is unread too
            ramLost,       // the count started again in between
            lostNow,       // ... in the boot that runs
            otherProbe,    // the place is another probe's
            unlogged,      // the last boot read had logged nothing when its session began
            nothingRead,   // ... and nothing of it was read
            followed,      // the printer before read a second boot too
            goneTaken,   // probeGone, and the printer behind it was killed before it had written anything
            lostRead,   // the count started again in the one boot read in between
            lostLater,   // ... in the boot that runs, which logs only behind the next printer's start
            lostBefore   // ... in the boot read last, which still runs: said then
        };
        constexpr std::uint64_t first{0x1111'2222'3333'4444U};   // the images' build ids
        constexpr std::uint64_t second{0x5555'6666'7777'8888U};
        for(auto const since : {Since::none,
                                Since::killed,
                                Since::ended,
                                Since::someRead,
                                Since::someTaken,
                                Since::runningTaken,
                                Since::probeGone,
                                Since::image,
                                Since::replaced,
                                Since::ramLost,
                                Since::lostNow,
                                Since::otherProbe,
                                Since::unlogged,
                                Since::nothingRead,
                                Since::followed,
                                Since::goneTaken,
                                Since::lostRead,
                                Since::lostLater,
                                Since::lostBefore})
        {
            auto const dir = std::filesystem::temp_directory_path()
                           / ("uc_log_probe_reader_between_" + std::to_string(::getpid()));
            std::filesystem::remove_all(dir);
            std::filesystem::create_directories(dir);
            auto const        file = dir / "probe_place";
            auto const        log  = dir / "killed.rttlog";
            std::string const header
              = "recv_time_utc,channel,file,line,function,level,uc_time,message,module\n";
            {
                std::ofstream out{log};
                out << header;
            }
            Bench bench;
            bench.countAt     = countAt;
            auto const killed = since != Since::ended && since != Since::followed;
            bool const none   = since == Since::none || since == Since::lostBefore;
            bool const late   = since == Since::unlogged || since == Since::nothingRead;
            // a printer whose merge holds every line until it ends
            auto const unwritten = [&](Said& said) {
                said.afterWritten = [](auto const&) {};
                said.writeAll     = [&] {
                    return std::optional{
                      uc_log::printer::WrittenLog{.file = log, .size = header.size(), .ahead = {}}
                    };
                };
            };
            // boot `count` logs `lines` lines; under the probe's mutex
            auto const boot = [&](std::uint32_t count, std::uint64_t build, bool lost = false) {
                bench.rtt.reinit(epochAt, build);
                setCount(bench, count, bench.memory.get32(epochAt) & 0xFFFFU, lost);
                bench.rtt.produce(0, frame(0));
                bench.rtt.produce(0, frame(0));
            };
            {
                std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                bench.memory.put32(epochAt, 2);
                bench.rtt.reinit(epochAt, first);
                // (the count's mark: a boot before this one where it has not logged yet)
                setCount(bench, late ? 7 : 8, late ? 2 : 4, since == Since::lostBefore);
            }
            bench.said.catalog = "the first image";
            if(killed) { unwritten(bench.said); }
            bench.start("RP2350_M33_0", uc_log::printer::ReaderOptions{.placeFile = file}, true);
            CHECK(waitFor([&] { return std::filesystem::exists(file); }, 4s), "the place is kept");
            if(since == Since::unlogged) {
                std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                setCount(bench, 8, 4, false);
            }
            unsigned const read = since == Since::nothingRead ? 0 : 2;
            bench.log(read);
            CHECK(bench.logged(read), "boot 8 read");
            if(since == Since::followed) {
                {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    boot(9, first);
                }
                CHECK(bench.logged(4), "boot 9 read");
            }
            auto const leave = [&](std::unique_ptr<Reader>& reader) {
                if(killed) {
                    Clock::sleep_for(100ms);
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    bench.probe.gone = true;
                }
                if(killed) {
                    CHECK(waitFor(
                            [&] {
                                std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                                return bench.probe.rttClients() == 0;
                            },
                            5s),
                          "the printer is gone");
                }
                reader.reset();
                std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                bench.probe.gone = false;
            };
            leave(bench.reader);
            bool const  another = since == Since::image;
            bool const  lost    = since == Since::ramLost || since == Since::lostRead;
            std::size_t lines   = killed ? read : 0;   // (the killed printer's)
            bool const  some
              = since == Since::someRead || since == Since::someTaken || since == Since::lostRead;
            auto const next = [&](Said& said) {
                said.catalog = another ? "the second image" : "the first image";
                return makeReader(said,
                                  "RP2350_M33_0",
                                  uc_log::printer::ReaderOptions{.placeFile = file},
                                  true,
                                  "fake.hex",
                                  false,
                                  countAt);
            };
            if(!none) {
                std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                if(!(since == Since::followed)) { boot(lost ? 1 : 9, first, lost); }
                static_cast<void>(bench.probe.pumpOnce());   // the boot ends the session
                if(some) {
                    CHECK(bench.probe.beginForAway(), "the probe begins boot 9's");
                    static_cast<void>(bench.probe.pumpOnce());
                    lines += 2;
                }
            }
            if(since == Since::someTaken) {
                Said taking;
                unwritten(taking);
                auto taker = next(taking);
                CHECK(logged(taking, 4), "a second printer: the first one's lines and boot 9's");
                leave(taker);
            }
            if(!none) {
                std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                boot(lost ? 2 : 10, first);
                static_cast<void>(bench.probe.pumpOnce());
                boot(lost                      ? 3
                     : since == Since::lostNow ? 1
                                               : 11,
                     another ? second : first,
                     since == Since::lostNow);
                if(since == Since::lostLater) {
                    bench.rtt.reinit(epochAt, first);
                    bench.memory.put32(countAt, 0xDEAD'BEEFU);   // (RAM as it came up)
                    bench.memory.put32(countAt + 4, 0x1234'5678U);
                }
                if(since == Since::probeGone || since == Since::goneTaken) {
                    bench.probe.restart();
                }
                if(since == Since::replaced) {
                    bench.probe.onReset = [&boot](HostWire::Reset const&) { boot(12, first); };
                }
                if(since == Since::otherProbe) { bench.probe.serial ^= 1U; }
            }
            if(since == Since::runningTaken
               || since == Since::goneTaken) {   // ... and says it, into a log of its own
                Said taking;
                unwritten(taking);
                auto taker = next(taking);
                CHECK(logged(taking, 4) && taking.messagesWith("2 boots passed unread") == 1,
                      "a second printer: the first one's lines and boot 11's");
                leave(taker);
            }
            Said said;
            auto again = [&] {
                if(since != Since::replaced) { return next(said); }
                // asked for before the reader reaches the probe: a session begun first reads the boot that runs
                std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                auto                               reader = next(said);
                reader->resetTarget();
                return reader;
            }();
            CHECK(logged(said, lines), "the lines of the boots before");
            if(none) { bench.log(1); }
            if(since == Since::lostLater) {
                Clock::sleep_for(500ms);
                std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                setCount(bench, 1, bench.memory.get32(epochAt) & 0xFFFFU, true);
                bench.rtt.produce(0, frame(0));
            }
            Clock::sleep_for(2s);
            std::string_view const expected = [&]() -> std::string_view {
                switch(since) {
                case Since::killed:
                case Since::ended:
                case Since::probeGone:
                case Since::image:
                case Since::unlogged:
                case Since::runningTaken:
                case Since::goneTaken:   return "2 boots passed unread (boots that logged 8 -> 10)";
                case Since::replaced:    return "3 boots passed unread (boots that logged 8 -> 11)";
                case Since::someRead:
                case Since::someTaken:   return "1 boot passed unread (boots that logged 9 -> 10)";
                case Since::nothingRead: return "3 boots passed unread (boots that logged 7 -> 10)";
                case Since::followed:    return "1 boot passed unread (boots that logged 9 -> 10)";
                case Since::lostRead:    return "1 boot passed unread (boots that logged 1 -> 2)";
                case Since::ramLost:     return "moved from 8 to 3: boots may have passed unread";
                case Since::lostLater:
                case Since::lostNow:     return "the count of boots that logged starts again";
                case Since::none:
                case Since::lostBefore:
                case Since::otherProbe:  return {};
                }
                return {};
            }();
            auto const restarts = said.messagesWith("the count of boots that logged starts again");
            auto const told     = said.messagesWith("passed unread")
                                + (since == Since::lostRead ? restarts - 1 : restarts);
            bool const right
              = expected.empty() ? told == 0 : told == 1 && said.messagesWith(expected) == 1;
            CHECKF(right,
                   "case %d: the boots nobody read, said once: %s",
                   static_cast<int>(since),
                   std::string{expected}.c_str());
            if(!right) { said.dump(); }
            // and from there on as ever: one boot nobody reads, the next one read
            {
                std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                std::uint32_t const                now = bench.memory.get32(epochAt + 4) >> 16U;
                boot(now + 1, another ? second : first);
                boot(now + 2, another ? second : first);
            }
            auto const before = said.messagesWith("1 boot passed unread");
            Clock::sleep_for(2s);
            CHECKF(said.messagesWith("1 boot passed unread") == before + 1
                     && said.messagesWith("passed unread") <= 2,
                   "case %d: the next one nobody read",
                   static_cast<int>(since));
            again.reset();
            bench.probe.onReset = {};
            std::filesystem::remove_all(dir);
        }
    }

    // The image's announced-reset block at announcedAt, valid; nothing asked yet. Under the probe's mutex.
    void announcedBlock(Bench& bench) {
        namespace ar = uc_log::host_rtt::announced_reset;
        bench.memory.put32(announcedAt, ar::magicValue);
        bench.memory.put32(announcedAt + ar::ackOffset, 0);
        bench.memory.put32(announcedAt + 8, 0);
    }

    // The firmware announces a reset (Kvasir::AnnouncedReset::announce): the next request, the default pause. Under
    // the probe's mutex.
    void announce(Bench& bench) {
        namespace ar = uc_log::host_rtt::announced_reset;
        bench.memory.put32(announcedAt + 8,
                           (bench.memory.get32(announcedAt + ar::ackOffset) + 1U) & 0xFFFFU);
    }

    // The host acked the request. Under the probe's mutex.
    bool acked(Bench& bench) {
        namespace ar       = uc_log::host_rtt::announced_reset;
        auto const request = bench.memory.get32(announcedAt + 8);
        return request != 0 && bench.memory.get32(announcedAt + ar::ackOffset) == request;
    }

    bool waitAcked(Bench& bench) {
        return waitFor(
          [&] {
              std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
              return acked(bench);
          },
          5s);
    }

    // Every request is a turn of the probe in front of its pump: one in the middle of a burst puts a hole into a small
    // ring (a 1 KiB ring written at ~0.9 MB/s fills in ~1.1 ms; a request costs a turn). While passes read bytes, the
    // halt look comes every busyHaltPoll - and the announced-reset block is read at that cadence too (it was read
    // every 10 ms whatever the ring did: the firmware waits >= 0.5 s for its ack).
    void fewRequestsWhileTheRingIsBusy() {
        Bench bench;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.memory.put32(epochAt, 2);
            announcedBlock(bench);
        }
        bench.announced = true;
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        auto const asked = [&] {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            return std::pair{bench.probe.requests, bench.probe.requestsByKind};
        };
        auto const busyFor = [&](std::chrono::milliseconds span) {
            auto const end = Clock::now() + span;
            while(Clock::now() < end) {
                {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    bench.rtt.produce(0, frame(0));
                }
                Clock::sleep_for(200us);
            }
        };
        busyFor(200ms);
        auto const before = asked();
        busyFor(1000ms);
        auto const after = asked();
        auto const kind  = [&](std::size_t k) {
            auto const at = [k](auto const& m) { return m.contains(k) ? m.at(k) : 0U; };
            return at(after.second) - at(before.second);
        };
        auto const access = kind(HostWire::Body{HostWire::Access{}}.index());
        // the DHCSR look and the announced-reset block's read, each every busyHaltPoll (50 ms): 2 x 20
        CHECK(access <= 2 * 1000 / 50 + 10, "few memory reads in a second of a busy ring");
        CHECK(access >= 1000 / 50,
              "and still the announced-reset block is read: a reset is answered");
        if(access > 50 || access < 20) {
            std::printf("    in 1 s of a busy ring: %u requests, %u memory reads\n",
                        after.first - before.first,
                        access);
        }
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            announce(bench);
        }
        // answered while the ring stays busy: the block is read at the busy cadence, not only once it is quiet
        bool answered = false;
        for(int i = 0; i != 50 && !answered; ++i) {
            busyFor(10ms);
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            answered = acked(bench);
        }
        CHECK(answered, "a reset announced in the busy ring is answered while it is busy");
    }

    // The reset the firmware does behind the ack: a boot (its block back, the epoch and the count moved) that logs.
    // Under the probe's mutex.
    void resetAfterAck(Bench&        bench,
                       std::uint32_t count,
                       unsigned      lines) {
        bench.rtt.writeId();
        bootAndLog(bench, count, lines);
    }

    // A reset the firmware announces: the printer closes RTT on the probe for the pause it keeps (RttClose::resetPause
    // - back on its place behind it), and the session the probe begins when it is back reads the new boot whole as its
    // own: no "booted again" on the way, one session more. Closed without the pause, its place was taken for one
    // closed for good; the next source ended at the new boot's RttSession as at a boot nobody saw, the boot's lines
    // were handed to the session behind it.
    void announcedResetClosesForThePause() {
        namespace ar = uc_log::host_rtt::announced_reset;
        Bench bench;
        bench.countAt   = countAt;
        bench.announced = true;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            announcedBlock(bench);
            bench.memory.put32(epochAt, 2);
            setCount(bench, 3, 2, false);
        }
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        auto const sessions = bench.reader->sessionCount();
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.rtt.produce(0, frame(0));   // the boot's last line, right before it announces
            announce(bench);
        }
        CHECK(waitAcked(bench), "the printer answers the reset");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.lastRttClose
                    && bench.probe.lastRttClose->resetPause == ar::printerPause
                    && bench.probe.lastRttClose->place == 0,
                  "RTT closed on the probe for the pause the printer keeps");
            resetAfterAck(bench, 4, 3);
        }
        CHECK(bench.logged(5, 10s), "the last line before the reset, then the new boot's three");
        Clock::sleep_for(500ms);
        CHECK(bench.reader->sessionCount() == sessions + 1, "in one session after the pause");
        CHECK(!bench.said.anyMessage("booted again") && !bench.said.anyMessage("passed unread"),
              "no boot nobody saw, no boot unread");
        if(bench.said.anyMessage("booted again") || bench.said.anyMessage("passed unread")) {
            bench.said.dump();
        }
    }

    // The firmware's wait for the ack runs out while the printer drains and closes (a second core logging on behind
    // the announcing one keeps the probe's drain going past the bound): the target
    // has reset when the close is done, its new boot set its control block and its announce block up. The printer
    // writes nothing there - before, it cleared that boot's RTT id and acked into its block, and "no RTT control
    // block the probe can read" followed, the boot passed unread - and the boot is read behind the pause.
    void resetWhileTheDrainGoesOn() {
        namespace ar = uc_log::host_rtt::announced_reset;
        Bench bench;
        bench.countAt   = countAt;
        bench.announced = true;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            announcedBlock(bench);
            bench.memory.put32(epochAt, 2);
            setCount(bench, 3, 2, false);
        }
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        bool resetInTheDrain = false;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.onRttClose = [&](auto const& close) {
                if(close.resetPause == std::chrono::milliseconds{0} || resetInTheDrain) { return; }
                resetInTheDrain = true;
                // the wait ran out: the chip reset, the new boot's .data holds a fresh announce block
                announcedBlock(bench);
                resetAfterAck(bench, 4, 3);
            };
            bench.rtt.produce(0, frame(0));
            announce(bench);
        }
        CHECK(
          waitFor([&] { return bench.said.anyMessage("while the printer drained its rings"); }, 5s),
          "said: the reset came while the rings were drained");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(resetInTheDrain, "the target reset inside the close");
            CHECK(bench.memory.get32(ramBase) != 0, "the new boot's control block keeps its id");
            CHECK(bench.memory.get32(announcedAt + ar::ackOffset) == 0,
                  "no ack written into the new boot's block");
        }
        CHECK(bench.logged(5, 10s), "the last line before the reset, then the new boot's three");
        CHECK(!bench.said.anyMessage("passed unread")
                && !bench.said.anyMessage("no RTT control block"),
              "the new boot is read, not passed unread");
        if(bench.said.anyMessage("passed unread") || bench.said.anyMessage("no RTT control block"))
        {
            bench.said.dump();
        }
    }

    // A printer stopped in the pause of an announced reset does not come back: it closes its place for good from a
    // connection of its own (RttClose::place) - the probe would read for it after the pause. One reset in the pause
    // closes it the same way, before the reset.
    void placeClosedInThePause() {
        Bench bench;
        bench.announced = true;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            announcedBlock(bench);
            bench.memory.put32(epochAt, 2);
        }
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        std::uint64_t token{};
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            token = bench.probe.lastRttOpened.token;
            announce(bench);
        }
        CHECK(waitAcked(bench), "the printer answers the reset");
        Clock::sleep_for(200ms);
        bench.reader.reset();
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(token != 0 && bench.probe.placeCloses == 1 && bench.probe.lastRttClose
                    && bench.probe.lastRttClose->place == token,
                  "stopped in the pause: its place closed for good");
        }

        Bench other;
        other.announced = true;
        {
            std::scoped_lock<std::mutex> const lock{other.probe.mutex};
            announcedBlock(other);
            other.memory.put32(epochAt, 2);
        }
        other.log(1);
        other.start("RP2350_M33_0", {}, true);
        CHECK(other.logged(1), "a session runs");
        {
            std::scoped_lock<std::mutex> const lock{other.probe.mutex};
            announce(other);
        }
        CHECK(waitAcked(other), "the printer answers the reset");
        std::optional<std::expected<void, std::string>> result;
        Clock::Thread asks{[&] { result = other.reader->resetAndWait(20s); }};
        Clock::sleep_for(100ms);
        {
            std::scoped_lock<std::mutex> const lock{other.probe.mutex};
            resetAfterAck(other, 0, 1);
        }
        asks.join();
        {
            std::scoped_lock<std::mutex> const lock{other.probe.mutex};
            CHECK(other.probe.resets == 1 && other.probe.placeClosesAtReset == 1,
                  "a reset asked in the pause: the place closed for good before it");
        }
        CHECK(result && result->has_value(), "and the reset comes back");
    }

    // A reset of the printer's own while every boot announces the next reset at once (a tour of resets): each
    // session ends in its first pass, before any pass set the reader's status - the log comes back all the same.
    // Waited on the status, resetAndWait said "reset, but the log did not come back" every time.
    void resetBackWhileEveryBootAnnounces() {
        Bench bench;
        bench.announced = true;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            announcedBlock(bench);
            bench.memory.put32(epochAt, 2);
        }
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        std::atomic<bool> touring{true};
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.onReset = [&bench](HostWire::Reset const&) {
                bench.rtt.writeId();
                bench.rtt.reinit(epochAt);
                bench.rtt.produce(0, frame(0));
                announce(bench);   // the new boot asks for the next reset at once
            };
        }
        Clock::Thread tour{[&] {
            while(touring) {
                {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    if(acked(bench)) {
                        resetAfterAck(bench, 0, 1);
                        announce(bench);
                    }
                }
                Clock::sleep_for(20ms);
            }
        }};
        auto const    result = bench.reader->resetAndWait(8s);
        touring              = false;
        tour.join();
        CHECK(result.has_value(), "the printer's reset: the log came back");
        if(!result) { std::printf("    %s\n", result.error().c_str()); }
        std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
        bench.probe.onReset = {};
    }

    // A connection cut right behind a session's beginning (the boot behind an announced reset has not logged yet):
    // the next connection goes on in that session with the words read at its beginning, kept in the place - with the
    // words of the session before, the boot's own count was one short, and the next boot was said unread.
    void cutBehindASessionsBeginning() {
        Bench bench;
        bench.countAt   = countAt;
        bench.announced = true;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            announcedBlock(bench);
            bench.memory.put32(epochAt, 2);
            setCount(bench,
                     2,
                     0,
                     false);   // the boot of epoch 2 has not logged when the session begins
        }
        bench.start("RP2350_M33_0", {}, true);
        CHECK(waitFor(
                [&] {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    return bench.probe.rttOpens != 0;
                },
                5s),
              "RTT open on the probe");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            setCount(bench, 3, 2, false);   // its first record
            bench.rtt.produce(0, frame(0));
        }
        CHECK(bench.logged(1), "a session runs");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            announce(bench);
        }
        CHECK(waitAcked(bench), "the printer answers the reset");
        auto const sessions = bench.reader->sessionCount();
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.rtt.writeId();
            bench.rtt.reinit(
              epochAt);   // the boot behind the reset, not logged yet: the count still boot 2's
        }
        CHECK(waitFor([&] { return bench.reader->sessionCount() == sessions + 1; }, 10s),
              "the printer back after the pause, in the new boot's session");
        Clock::sleep_for(300ms);   // its beginning handed out
        unsigned resumes{};
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            resumes = bench.probe.rttResumes;
            bench.probe.cut();
        }
        CHECK(waitFor(
                [&] {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    return bench.probe.rttResumes != resumes;
                },
                5s),
              "the next connection goes on at the place");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            setCount(bench, 4, bench.memory.get32(epochAt) & 0xFFFFU, false);
            for(unsigned i = 0; i != 3; ++i) { bench.rtt.produce(0, frame(0)); }
        }
        CHECK(bench.logged(4), "the boot's lines");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            announce(bench);
        }
        CHECK(waitAcked(bench), "the printer answers the next reset");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            resetAfterAck(bench, 5, 2);
        }
        CHECK(bench.logged(6, 10s), "and the next boot's");
        Clock::sleep_for(500ms);
        CHECK(!bench.said.anyMessage("passed unread"), "no boot said unread");
        if(bench.said.anyMessage("passed unread")) { bench.said.dump(); }
    }

    // The printer's own reset: the boot behind it is the one the printer started, and its session is the place's
    // next one - not "a boot nobody saw" (the RTT epoch moved: taken for one, the source ended at its first block,
    // "the target booted again" was said and a connection more was needed). Where that boot announces its next reset
    // at once (a tour of resets), the printer met the request with the source that had ended: its drain took nothing
    // of the boot, the ack went out all the same, and the boot's lines came a session late - for every boot of the
    // tour behind it.
    // The printer's own reset while a second printer reads the same session of the pump: that session ends at the boot
    // for the pump, which tells the first printer's place so too - in front of the beginning of the session its reset
    // started. The first's next source ends there, in no session of its own, and the one behind it reads the boot.
    // (Told the open's epoch - the new boot's - as that of the session that ended, the reader waited for a boot with
    // another one: for ever on a target that boots no more. The second printer's log stood still with it: the
    // first's place held the stream.)
    void ownResetWhileAnotherReads() {
        Bench bench;
        bench.countAt   = countAt;
        bench.announced = true;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            announcedBlock(bench);
            bench.memory.put32(epochAt, 2);
            setCount(bench, 3, 2, false);
            bench.probe.onReset = [&bench](HostWire::Reset const&) { bootAndLog(bench, 4, 2); };
        }
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        Said second;
        auto other = makeReader(second, "RP2350_M33_0", {}, true, "fake.hex", false, countAt, true);
        CHECK(waitFor(
                [&] {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    return bench.probe.rttClients() == 2;
                },
                5s),
              "a second printer joins the probe's pump");
        CHECK(bench.reader->resetAndWait(10s).has_value(), "the first printer's reset");
        CHECK(logged(second, 2, 10s),
              "the second reads the boot behind it: the pump's session went on to it");
        // mutation: the open's epoch told as that of a session the source never began
        CHECK(exactly(bench, 3), "and so does the first: the boot's two lines, each once");
        bench.log(2);
        CHECK(exactly(bench, 5) && logged(second, 4, 10s), "both log on");
        CHECK(!bench.said.anyMessage("passed unread")
                && !bench.said.anyMessage("waiting for the RTT control block"),
              "no boot unread, none waited for");
        if(bench.said.entryCount() != 5) { bench.said.dump(); }
        other.reset();
    }

    // A reset from outside whose boot is complete before the session's source opens, behind the reader's look at the
    // reset bit in front of the session: the source begins in that boot, with its epoch. The bit, seen in a pass,
    // ended the session as "reset from outside" with that epoch as the one to see change - and the reader waited for
    // a boot with another one, for ever. Looked at once more behind the open: a new session, without that wait.
    void resetBetweenTheLookAndTheOpen() {
        Bench bench;
        bench.countAt = countAt;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.memory.put32(epochAt, 2);
            setCount(bench, 3, 2, false);
            bench.probe.onRttOpen = [&bench] {
                bench.probe.onRttOpen = {};
                bench.probe.coreReset();
                bootAndLog(bench, 4, 2);
            };
        }
        bench.start("RP2350_M33_0", {}, true);
        CHECK(exactly(bench, 2), "the boot's two lines are read, each once");
        // mutation: the bit left to the first pass
        CHECK(bench.said.anyMessage("was reset while this RTT session began")
                && !bench.said.anyMessage("reset from outside"),
              "the reset is said as one in front of the session, not as one from outside in it");
        CHECK(!bench.said.anyMessage("waiting for the RTT control block"),
              "and no boot with another epoch is waited for");
        if(bench.said.entryCount() != 2) { bench.said.dump(); }
    }

    void ownResetIsTheSessionsBoot() {
        Bench bench;
        bench.countAt   = countAt;
        bench.announced = true;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            announcedBlock(bench);
            bench.memory.put32(epochAt, 2);
            setCount(bench, 3, 2, false);
            bench.probe.onReset = [&bench](HostWire::Reset const&) { bootAndLog(bench, 4, 2); };
        }
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        auto const sessions = bench.reader->sessionCount();
        unsigned   opens{};
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            opens = bench.probe.rttOpens;
        }
        CHECK(bench.reader->resetAndWait(10s).has_value(), "the printer's reset");
        CHECK(exactly(bench, 3), "the boot behind it, its two lines");
        CHECK(bench.reader->sessionCount() == sessions + 1, "in one session");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.rttOpens == opens + 1,
                  "and one opening of RTT: nothing was to be taken in front of the reset");
        }
        CHECK(!bench.said.anyMessage("booted again") && !bench.said.anyMessage("passed unread"),
              "no boot nobody saw, none unread: the printer started it");

        // the boot behind the next reset asks for its own reset at once
        std::size_t atAck{};
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.onReset = [&bench](HostWire::Reset const&) {
                bootAndLog(bench, 5, 2);
                announce(bench);
            };
        }
        CHECK(bench.reader->resetAndWait(10s).has_value(), "the printer's next reset");
        CHECK(waitFor(
                [&] {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    if(!acked(bench)) { return false; }
                    atAck = bench.said.entryCount();
                    return true;
                },
                10s),
              "the boot's reset is answered");
        CHECK(atAck == 5, "behind the boot's own two lines: read by the session that answers");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.onReset = {};
            resetAfterAck(bench, 6, 1);
        }
        CHECK(exactly(bench, 6), "and the boot behind that one: every line once");
        // the printer's reset of a boot it read from a reset the firmware announced: the pause is history, the
        // place was opened since - nothing is taken in front of this reset either
        unsigned atReset{};
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            opens               = bench.probe.rttOpens;
            bench.probe.onReset = [&bench, &atReset](HostWire::Reset const&) {
                atReset = bench.probe.rttOpens;
                bootAndLog(bench, 7, 1);
            };
        }
        CHECK(bench.reader->resetAndWait(10s).has_value(), "a reset behind an announced one");
        CHECK(exactly(bench, 7), "its boot's line");
        CHECK(atReset == opens, "no session in front of the reset");
        CHECK(!bench.said.anyMessage("booted again") && !bench.said.anyMessage("passed unread"),
              "still no boot nobody saw, none unread");
        if(atAck != 5 || atReset != opens || bench.said.anyMessage("booted again")
           || bench.said.anyMessage("passed unread"))
        {
            bench.said.dump();
        }
    }

    // The printer's own download, and its reset behind it: the boot is the image it loaded and started, its session
    // the place's next one - where the RTT epoch came out another one behind the download, it was taken for a boot
    // nobody saw ("the target booted again", a session more).
    void ownFlashIsTheSessionsBoot() {
        FlashBench bench{"probe_reader_flash_own_boot"};
        bench.countAt = countAt;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.memory.put32(epochAt, 2);
            setCount(bench, 3, 2, false);
            bench.probe.onReset = [&bench](HostWire::Reset const&) { bootAndLog(bench, 4, 2); };
        }
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        auto const sessions = bench.reader->sessionCount();
        auto const flashed  = bench.reader->flashAndWait(20s);
        CHECK(flashed.has_value(), "the printer flashes the target");
        CHECK(exactly(bench, 3), "the boot of the image, its two lines");
        CHECK(bench.reader->sessionCount() == sessions + 1, "in one session");
        CHECK(!bench.said.anyMessage("booted again"), "no boot nobody saw: the printer started it");
        if(!flashed || bench.said.anyMessage("booted again")) { bench.said.dump(); }
    }

    // A boot nobody announced whose image asks for its next reset right away, while a session still reads the boot
    // before it: the pump meets the boot in the drain that answers the request, the source ends there - and what the
    // target's rings hold now is the new boot's, which no drain of this source reaches. Answered from that source, the
    // new boot's log stayed in the rings behind the ack and was gone with the reset. The request is the next
    // session's to answer: it reads the boot first.
    void noAnswerFromASourceEndedAtABoot() {
        Bench bench;
        bench.countAt   = countAt;
        bench.announced = true;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            announcedBlock(bench);
            bench.memory.put32(epochAt, 2);
            setCount(bench, 3, 2, false);
        }
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        std::size_t atAck{};
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            // (no pass of the pump's own: the drain that answers the request is the one that meets the boot)
            bench.probe.passesAWork = 0;
            bootAndLog(bench, 4, 2);
            announce(bench);
        }
        CHECK(waitFor(
                [&] {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    if(!acked(bench)) { return false; }
                    atAck = bench.said.entryCount();
                    return true;
                },
                10s),
              "the boot's reset is answered");
        CHECK(atAck == 3, "by a session that read the boot's two lines first");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.passesAWork = 16;
            resetAfterAck(bench, 5, 1);
        }
        CHECK(exactly(bench, 4), "and the boot behind it: every line once, none lost");
        CHECK(!bench.said.anyMessage("passed unread"), "no boot unread");
        if(atAck != 3 || bench.said.anyMessage("passed unread")) { bench.said.dump(); }
    }

    // The session is over for an announced reset (the reader's connection gone, its pause running), under the
    // probe's mutex: the boot behind that reset logs `lines`, and the probe - its pause over, the printer not back -
    // reads them for the printer's place in a session it begins itself.
    void bootReadInThePause(Bench&        bench,
                            std::uint32_t count,
                            unsigned      lines) {
        resetAfterAck(bench, count, lines);
        CHECK(bench.probe.pauseOver(),
              "the pause over at the probe: the printer's place is read for");
        CHECK(bench.probe.beginForAway(), "in a session the probe begins");
        static_cast<void>(bench.probe.pumpOnce());
    }

    // The printer's own reset asked inside the pause of a reset the firmware announced. The probe reads for the
    // printer from the pause's end (the boot behind the announced reset), so the printer - back to reset the target -
    // first takes what the probe read there, then resets; the boot behind its reset is the next session's, read from
    // its first line and answered when it announces its next reset at once. Before: the place closed and the target
    // reset at once - the boot the probe had read was said "passed unread, replaced now by the printer" and its
    // lines came behind the reset; the probe kept its session of that boot for the place, the printer joined it
    // behind the reset, its first pass ended it, nothing read the new boot - and its announced reset was answered
    // from that ended source: its log never read.
    void resetAskedInThePause() {
        Bench bench;
        bench.countAt   = countAt;
        bench.announced = true;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            announcedBlock(bench);
            bench.memory.put32(epochAt, 2);
            setCount(bench, 3, 2, false);
        }
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            announce(bench);
        }
        CHECK(waitAcked(bench), "the printer answers the reset");
        CHECK(waitFor([&] { return bench.reader->isPausedForReset(); }, 5s),
              "and keeps the pause, its connection gone");
        std::size_t atReset{};
        std::size_t atAck{};
        unsigned    closesAtReset{};
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.onReset = [&](HostWire::Reset const&) {
                atReset       = bench.said.entryCount();
                closesAtReset = bench.probe.rttCloses;
                bootAndLog(bench, 5, 2);
                announce(
                  bench);   // the boot behind the printer's reset asks for the next one at once
            };
        }
        std::optional<std::expected<void, std::string>> result;
        Clock::Thread asks{[&] { result = bench.reader->resetAndWait(20s); }};
        Clock::sleep_for(100ms);
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bootReadInThePause(bench, 4, 2);
        }
        CHECK(waitFor(
                [&] {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    if(bench.probe.resets == 0 || !acked(bench)) { return false; }
                    atAck = bench.said.entryCount();
                    return true;
                },
                20s),
              "the reset, and the reset the boot behind it announces answered");
        asks.join();
        CHECK(result && result->has_value(), "the printer's reset comes back");
        CHECK(atReset == 3, "what the probe read in the pause is logged before the printer resets");
        CHECK(atAck == 5, "the boot behind the reset is read before its own reset is answered");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.resets == 1 && closesAtReset == 2,
                  "one reset, behind a session of the printer's own that read the place up and "
                  "closed it");
            bench.probe.onReset = {};
            resetAfterAck(bench, 6, 1);
        }
        CHECK(exactly(bench, 6), "and the boot behind that: every line of every boot once");
        CHECK(!bench.said.anyMessage("booted again") && !bench.said.anyMessage("passed unread"),
              "no boot nobody saw, none unread");
        if(atReset != 3 || atAck != 5 || bench.said.anyMessage("booted again")
           || bench.said.anyMessage("passed unread"))
        {
            bench.said.dump();
        }
    }

    // The printer's own flash asked inside the pause of a reset the firmware announced: it takes what the probe read
    // for its place behind the pause first (a session that opens the place again and closes it as a kept one), then
    // downloads. The place must end closed for good: the flash forgets it on the printer's side, and one the probe
    // keeps away and not closed held the stream ring against the flashed boot's new place for resumeGrace (~2 s of a
    // fast log lost on the target) - closed for good only before that session, it was open again behind it.
    void flashAskedInThePause() {
        FlashBench bench{"probe_reader_flash_in_pause"};
        bench.countAt   = countAt;
        bench.announced = true;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            announcedBlock(bench);
            bench.memory.put32(epochAt, 2);
            setCount(bench, 3, 2, false);
        }
        // the check in front of what is taken is not left for the flash that waits: the flash is why it is made
        std::atomic<int>  checks{0};
        std::atomic<bool> toldToLeave{false};
        // whose strings these are, that check says: they are asked for behind it
        std::atomic<int>  catalogs{0};
        std::atomic<bool> stringsFirst{false};
        bench.sessionStart = [&](uc_log::printer::DirectMemoryRead const&,
                                 uc_log::printer::LeaveCheck const& leave) {
            if(++checks == 2) { toldToLeave = leave(); }
        };
        bench.onCatalog = [&] { stringsFirst = stringsFirst || ++catalogs > checks; };
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            announce(bench);
        }
        CHECK(waitAcked(bench), "the printer answers the reset");
        CHECK(waitFor([&] { return bench.reader->isPausedForReset(); }, 5s),
              "and keeps the pause, its connection gone");
        unsigned resumesAtReset{};
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.onReset = [&](HostWire::Reset const&) {
                if(resumesAtReset == 0) { resumesAtReset = bench.probe.rttResumes; }
                bootAndLog(bench, 5, 2);
            };
        }
        std::optional<std::expected<void, std::string>> result;
        Clock::Thread asks{[&] { result = bench.reader->flashAndWait(20s); }};
        Clock::sleep_for(100ms);
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bootReadInThePause(bench, 4, 2);
        }
        asks.join();
        CHECK(result && result->has_value(), "the printer's flash comes back");
        if(!result || !result->has_value()) { bench.said.dump(); }
        CHECK(checks >= 2 && !toldToLeave, "the check of the paused place goes to its end");
        CHECK(catalogs >= 2 && !stringsFirst, "the strings of each log behind its check");
        bool keepsOne{};
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(resumesAtReset != 0, "the place taken back in front of the flash's reset");
            keepsOne = bench.probe.keepsAPlaceAway();
        }
        CHECK(!keepsOne,
              "behind the flash, no place of the printer's kept away and not closed for good");
        if(keepsOne) { bench.said.dump(); }
    }

    // The stop in the check in front of what is taken: left, and nothing of it logged - whose log it is is not known.
    void stoppedInThePausedCheck() {
        Bench bench;
        bench.countAt   = countAt;
        bench.announced = true;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            announcedBlock(bench);
            bench.memory.put32(epochAt, 2);
            setCount(bench, 3, 2, false);
        }
        std::atomic<int>  checks{0};
        std::atomic<bool> inCheck{false};
        bench.sessionStart = [&](uc_log::printer::DirectMemoryRead const&,
                                 uc_log::printer::LeaveCheck const& leave) {
            if(++checks != 2) { return; }
            inCheck          = true;
            auto const until = Clock::now() + 60s;
            while(!leave() && Clock::now() < until) { Clock::sleep_for(5ms); }
        };
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            announce(bench);
        }
        CHECK(waitAcked(bench), "the printer answers the reset");
        CHECK(waitFor([&] { return bench.reader->isPausedForReset(); }, 5s), "and keeps the pause");
        bench.reader->resetTarget();
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bootReadInThePause(bench, 4, 2);
        }
        CHECK(waitFor([&] { return inCheck.load(); }, 20s), "the check in front of what is taken");
        auto const logged = bench.said.entryCount();
        auto const start  = Clock::now();
        bench.reader.reset();
        CHECK(Clock::now() - start < 30s, "the stop does not wait for that check");
        CHECK(bench.said.entryCount() == logged, "and nothing is decoded on a check that was left");
        CHECK(!bench.said.anyMessage("read behind the announced reset is dropped"),
              "nor said to be another image's");
    }

    // The same, but the build's files are another image's than the one the target runs (a build finished meanwhile:
    // the reset - or the flash - is what brings the two together again): what the probe read in the pause is not
    // decoded with those strings in front of the reset. It stays in the place.
    void pausedPlaceOfAnotherImage() {
        Bench bench;
        bench.countAt   = countAt;
        bench.announced = true;
        bench.refuses   = std::make_shared<std::atomic<bool>>(false);
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            announcedBlock(bench);
            bench.memory.put32(epochAt, 2);
            setCount(bench, 3, 2, false);
        }
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            announce(bench);
        }
        CHECK(waitAcked(bench), "the printer answers the reset");
        CHECK(waitFor([&] { return bench.reader->isPausedForReset(); }, 5s), "and keeps the pause");
        bench.refuses->store(true);
        std::size_t atReset{};
        unsigned    opens{};
        unsigned    opensAtReset{};
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            opens               = bench.probe.rttOpens;
            bench.probe.onReset = [&](HostWire::Reset const&) {
                atReset      = bench.said.entryCount();
                opensAtReset = bench.probe.rttOpens;
                bench.refuses->store(false);   // the reset boots the build's image
                bootAndLog(bench, 5, 2);
            };
        }
        std::optional<std::expected<void, std::string>> result;
        Clock::Thread asks{[&] { result = bench.reader->resetAndWait(20s); }};
        Clock::sleep_for(100ms);
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bootReadInThePause(bench, 4, 2);
        }
        asks.join();
        CHECK(result && result->has_value(), "the printer's reset comes back");
        CHECK(atReset == 1 && opensAtReset == opens,
              "nothing taken in front of the reset: no session with another image's strings");
        CHECK(bench.said.anyMessage("read behind the announced reset is dropped"), "said");
        // what the place held is the other image's: never decoded with the build's strings
        CHECK(exactly(bench, 3), "the boot behind the reset alone");
        if(atReset != 1 || opensAtReset != opens) { bench.said.dump(); }
    }

    // The printer's connection lost while the target logs (the probe reads on for its place), and a reset asked of
    // the printer before it is back: the place is closed for good and the target reset - the probe's session, kept
    // for the place without passes, ends with the boot it read (`keeps`: a probe that kept it, as one did: the printer
    // back joins the old boot's session, whose first pass meets the boot). Either way the boot behind the reset, which
    // announces its next reset at once, is read whole before that reset is answered: the request is left to the
    // session that reads it.
    void resetBehindALostConnection(bool keeps) {
        Bench bench;
        bench.countAt   = countAt;
        bench.announced = true;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            announcedBlock(bench);
            bench.memory.put32(epochAt, 2);
            setCount(bench, 3, 2, false);
            bench.probe.keepsHeldAcrossReset = keeps;
        }
        bench.log(1);
        bench.start("RP2350_M33_0", {}, true);
        CHECK(bench.logged(1), "a session runs");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.gone = true;
        }
        CHECK(waitFor(
                [&] {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    return bench.probe.rttClients() == 0;
                },
                5s),
              "the reader's connection is gone, with RTT open");
        std::size_t atAck{};
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.rtt.produce(0, frame(0));   // the boot's last lines, read for the place
            bench.rtt.produce(0, frame(0));
            static_cast<void>(bench.probe.pumpOnce());
            bench.probe.onReset = [&bench](HostWire::Reset const&) {
                bootAndLog(bench, 4, 2);
                announce(bench);
            };
        }
        bench.reader->resetTarget();
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.gone = false;
        }
        CHECK(waitFor(
                [&] {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    if(bench.probe.resets == 0 || !acked(bench)) { return false; }
                    atAck = bench.said.entryCount();
                    return true;
                },
                20s),
              "the reset, and the reset the boot behind it announces answered");
        CHECK(atAck == 5,
              "behind every line: the two read while away, the two of the boot behind the reset");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.resets == 1 && bench.probe.placeClosesAtReset == 1,
                  "the place closed for good before the reset");
            bench.probe.onReset = {};
            resetAfterAck(bench, 5, 1);
        }
        CHECK(exactly(bench, 6), "and the boot behind that: every line once");
        if(atAck != 5) { bench.said.dump(); }
    }

    // A place kept in a file by the printer before this one, while another printer read another image on the same
    // target: what the probe appended for that place while it was away is that image's log. The printer here starts
    // while the other image runs (it holds at the gate), then flashes its build: the place is not taken across its own
    // download - it was, and the other image's log came decoded with this build's strings, that image's boot words
    // went to the ledger ("boots passed unread"), its session's end was said as "the target booted again", and the
    // reader waited for an RTT epoch other than the running boot's, for good. The boot of
    // the flashed image is read from its first line.
    void flashOverAnotherImagesPlace() {
        auto const dir = std::filesystem::temp_directory_path()
                       / ("uc_log_probe_reader_other_place_" + std::to_string(::getpid()));
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        auto const file = dir / "probe_place";
        FlashBench bench{"probe_reader_flash_other_place"};
        bench.countAt = countAt;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.memory.put32(epochAt, 2);
            setCount(bench, 3, 2, false);
        }
        bench.log(1);
        bench.start("RP2350_M33_0", uc_log::printer::ReaderOptions{.placeFile = file}, true);
        CHECK(bench.logged(1), "the printer before reads the build's image");
        CHECK(waitFor([&] { return std::filesystem::exists(file); }, 4s), "its place in the file");
        bench.reader.reset();
        // another image boots, and another printer reads it: the place kept for the one that stopped gets it too
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bootAndLog(bench, 9, 3);
        }
        {
            Said other;
            auto another
              = makeReader(other, "RP2350_M33_0", {}, true, bench.hexFile, false, countAt);
            CHECK(logged(other, 3), "another printer reads the other image");
        }
        // this printer: the other image runs; then its flash boots the build's image
        bench.refuses = std::make_shared<std::atomic<bool>>(true);
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.onReset = [&bench](HostWire::Reset const&) {
                bench.refuses->store(false);
                bootAndLog(bench, 4, 2);
            };
        }
        bench.start("RP2350_M33_0", uc_log::printer::ReaderOptions{.placeFile = file}, true);
        CHECK(waitFor([&] { return bench.said.anyMessage("not decoding"); }, 5s),
              "held at the gate");
        auto const flashed = bench.reader->flashAndWait(20s);
        CHECK(flashed.has_value(), "the printer flashes the build's image");
        CHECK(exactly(bench, 3), "the flashed boot's two lines, nothing of the other image");
        CHECK(!bench.said.anyMessage("booted again") && !bench.said.anyMessage("passed unread")
                && !bench.said.anyMessage("waiting for the RTT control block"),
              "no boot nobody saw, none unread, no wait for another epoch");
        bench.log(1);
        CHECK(exactly(bench, 4), "and the log goes on");
        if(bench.said.entryCount() != 4 || bench.said.anyMessage("booted again")) {
            bench.said.dump();
        }
        bench.reader.reset();
        std::filesystem::remove_all(dir);
    }

    // A printer started where another image ran since the one before it, whose first act is its flash: the boots counted
    // on both sides of its own download do not compare - the download wrote over the count, and the boots behind it are
    // the new image's. They were compared: "8 boots passed unread (20 -> 28)" for a boot nobody missed. What ran before
    // the download is said as what is known of it: the count went on, and none of it is in this log.
    void flashFirstCountsAnew() {
        auto const dir = std::filesystem::temp_directory_path()
                       / ("uc_log_probe_reader_flash_first_" + std::to_string(::getpid()));
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        auto const file = dir / "probe_place";
        FlashBench bench{"probe_reader_flash_first"};
        bench.countAt = countAt;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.memory.put32(epochAt, 2);
            setCount(bench, 20, 2, false);
        }
        bench.log(1);
        bench.start("RP2350_M33_0", uc_log::printer::ReaderOptions{.placeFile = file}, true);
        CHECK(bench.logged(1), "the printer before reads boot 20");
        CHECK(waitFor([&] { return std::filesystem::exists(file); }, 4s), "its place in the file");
        bench.reader.reset();
        // seven boots of another image; this printer holds at the gate, then its flash boots the build's
        bench.refuses = std::make_shared<std::atomic<bool>>(true);
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            for(std::uint32_t boot = 21; boot != 28; ++boot) { bootAndLog(bench, boot, 1); }
            bench.probe.onReset = [&bench](HostWire::Reset const&) {
                bench.refuses->store(false);
                bootAndLog(bench, 29, 2);
            };
        }
        bench.start("RP2350_M33_0", uc_log::printer::ReaderOptions{.placeFile = file}, true);
        CHECK(waitFor([&] { return bench.said.anyMessage("not decoding"); }, 5s),
              "held at the gate");
        CHECK(bench.reader->flashAndWait(20s).has_value(), "the printer flashes the build's image");
        CHECK(exactly(bench, 3), "the flashed boot's two lines");
        CHECK(bench.said.messagesWith("the count of boots that logged starts again") == 1,
              "the count starts again: said once");
        CHECK(!bench.said.anyMessage("passed unread"),
              "and nothing is counted from before the download to behind it");
        CHECK(bench.said.messagesWith("the boots that logged before it (20 -> 27) are not in this "
                                      "log")
                == 1,
              "what ran in between is said, with the count in front of the download");
        if(bench.said.anyMessage("passed unread") || !bench.said.anyMessage("20 -> 27")) {
            bench.said.dump();
        }
        // counted on from the flashed boot: one that passes unread behind it is said, exactly
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.gone = true;
        }
        CHECK(waitFor(
                [&] {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    return bench.probe.rttClients() == 0;
                },
                5s),
              "the reader's connection is gone");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bootAndLog(bench, 30, 1);
            static_cast<void>(bench.probe.pumpOnce());
            bootAndLog(bench, 31, 1);
            bench.probe.gone = false;
        }
        CHECK(waitFor(
                [&] {
                    return bench.said.anyMessage(
                      "1 boot passed unread (boots that logged 29 -> 30)");
                },
                10s),
              "a boot nobody read behind the flash is said");
        bench.reader.reset();
        std::filesystem::remove_all(dir);
    }

    // The reader's recovery ladder, halt capture and flash-ready gate on the probe's transport (the J-Link fake's cases:
    // rtt_reader/recovery_tests.hpp, target_ops_tests.hpp, flash_gate_tests.hpp). The chip package's words are read,
    // and its recovery written, through the probe's memory accesses; the core's state comes from the probe's DHCSR
    // reads and its registers from the probe's register reads.
    constexpr std::uint32_t chipWords
      = 0x4000'0000;   // a chip's interface registers, where a case has them

    void addChipWords(Bench& bench) {
        std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
        bench.probe.addRegion(chipWords, 0x100);
    }

    bool wordWritten(Bench&        bench,
                     std::uint32_t address,
                     std::uint32_t value) {
        std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
        return std::ranges::any_of(bench.probe.wordWrites, [&](auto const& w) {
            return w.address == address && w.value == value;
        });
    }

    // A quiet session whose stall signature holds on every read: said, the package's recovery written through the
    // probe; the ladder's next step (SYSRESETREQ in the session) when it holds on. A word that holds only now and then
    // is no stall.
    void stallThroughTheProbe() {
        Bench bench;
        addChipWords(bench);
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.setWord(chipWords,
                                0x0301'0803);   // the word's stuck state: both bits of the mask
        }
        bench.log(1);
        uc_log::printer::StallSignature stall{{{chipWords, 0x3, 0x3}},
                                              {JLink::MemoryWrite{chipWords + 8, 0x8000'0000}}};
        bench.start("RP2350_M33_0", uc_log::printer::ReaderOptions{.stall = std::move(stall)});
        CHECK(bench.logged(1), "a session runs");
        CHECK(waitFor([&] { return bench.said.anyMessage("the target is stalled"); }, 8s),
              "a quiet session on a stalled target: said");
        CHECK(waitFor([&] { return wordWritten(bench, chipWords + 8, 0x8000'0000); }, 3s),
              "the chip package's recovery written through the probe");
        CHECK(waitFor(
                [&] {
                    return wordWritten(bench,
                                       uc_log::printer::cortex_m::aircr,
                                       uc_log::printer::cortex_m::aircrSysResetReq);
                },
                12s),
              "the stall holds on: the ladder's next step, SYSRESETREQ, through the probe");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.setWord(chipWords, 0);
        }
        bench.log(1);
        CHECK(bench.logged(2), "the target logs again, the session reads it");
    }

    // --leave_stuck: the printer says once what it finds wrong with the target, and resets nothing; the probe is told
    // with every attach, and says that it left a stuck target alone.
    void stuckLeftAlone() {
        Bench bench;
        addChipWords(bench);
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.setWord(chipWords, 0x3);   // stallThroughTheProbe's stall
        }
        bench.log(1);
        uc_log::printer::StallSignature stall{{{chipWords, 0x3, 0x3}},
                                              {JLink::MemoryWrite{chipWords + 8, 0x8000'0000}}};
        bench.start("RP2350_M33_0",
                    uc_log::printer::ReaderOptions{.stall = std::move(stall), .leaveStuck = true});
        CHECK(bench.logged(1), "a session runs");
        // mutation: no look at a quiet target with the option (the log says "link is alive" over a dead one)
        CHECK(waitFor([&] { return bench.said.anyMessage("the target is stalled"); }, 8s),
              "a quiet session on a stalled target: said");
        Clock::sleep_for(20s);
        CHECK(bench.said.messagesWith("the target is stalled") == 1
                && bench.said.messagesWith(": left as it is (--leave_stuck)") == 1,
              "once, and that it is left as it is");
        CHECK(!wordWritten(bench, chipWords + 8, 0x8000'0000)
                && !wordWritten(bench,
                                uc_log::printer::cortex_m::aircr,
                                uc_log::printer::cortex_m::aircrSysResetReq),
              "nothing written into it");
        std::uint32_t resets{};
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.lastAttach.leaveStuck, "the probe is told not to reset it either");
            // the target's bus stops: every attach fails, and the probe says what it did not do
            resets                  = bench.probe.resets;
            bench.probe.attachFails = Failure::wait;
            bench.probe.uptime      = ProbeTime{5'000'000};
            bench.probe.freed
              = Freeing{.number = 1, .step = FreeStep::leftAlone, .at = ProbeTime{4'000'000}};
            bench.probe.cut();
        }
        CHECK(waitFor([&] { return bench.said.anyMessage("left it as it is"); }, 10s),
              "the probe left it alone: said");
        Clock::sleep_for(20s);
        std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
        CHECK(bench.probe.resets == resets, "nor does the printer reset it");
    }

    // ... and so with every other sign of a stuck target, wherever the reader looks for one: in a session, and at a
    // session's start while the flash is not mapped (that look reset the target whatever the option said).
    void lockupLeftAlone() {
        Bench bench;
        bench.log(1);
        bench.start("RP2350_M33_0", uc_log::printer::ReaderOptions{.leaveStuck = true});
        CHECK(bench.logged(1), "a session runs");
        auto const lockedUp = [&](bool is) {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.lockedUp = is;
        };
        lockedUp(true);
        CHECK(waitFor([&] { return bench.said.anyMessage("in lockup"); }, 8s),
              "a core in lockup: said");
        Clock::sleep_for(40s);
        CHECK(bench.said.messagesWith("in lockup") == 1
                && bench.said.messagesWith(": left as it is (--leave_stuck)") == 1,
              "once, and that it is left as it is");
        lockedUp(false);
        bench.log(1);
        CHECK(bench.logged(2), "the log goes on");
        lockedUp(true);
        CHECK(waitFor([&] { return bench.said.messagesWith("in lockup") == 2; }, 8s),
              "in lockup again behind that: said again");
        std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
        CHECK(bench.probe.resets == 0, "and never reset");
    }

    void stuckAtTheFlashGateLeftAlone() {
        struct Case {
            char const*   said;
            std::uint32_t pc;
            std::uint32_t xpsr;
            bool          halted;
        };

        constexpr std::uint32_t parkWord = chipWords + 0x10;
        constexpr std::array    cases{
          Case{                "in lockup", 0xEFFF'FFFEU, 0x0100'0000U,  true},
          Case{"halted in a fault handler",       0x2F8U, 0x0100'0003U,  true},
          Case{   "parked in its boot ROM",        0x30U, 0x0100'0000U, false}
        };
        for(auto const& c : cases) {
            Bench bench;
            addChipWords(bench);
            {
                std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                bench.probe.setWord(chipWords, 0x1);   // not mapped: the word below does not hold
                bench.probe.setWord(parkWord, c.halted ? 0U : 1U);
                bench.probe.halted        = c.halted;
                bench.probe.sleeping      = !c.halted;
                bench.probe.registers[15] = c.pc;
                bench.probe.registers[16] = c.xpsr;
            }
            bench.sessionStart = [](uc_log::printer::DirectMemoryRead const& read,
                                    uc_log::printer::LeaveCheck const&) {
                std::array<std::byte, 16> b{};
                static_cast<void>(read(chipWords, b));
            };
            bench.start("RP2350_M33_0",
                        uc_log::printer::ReaderOptions{
                          .park       = uc_log::printer::ParkSignature{.address = parkWord,
                                                                       .mask    = 1,
                                                                       .value   = 1,
                                                                       .pc      = 0x30U},
                          .flashReady = {{chipWords, 0x1, 0x0}},
                          .leaveStuck = true
            });
            CHECKF(waitFor([&] { return bench.said.anyMessage(c.said); }, 8s), "%s: said", c.said);
            Clock::sleep_for(20s);
            CHECKF(bench.said.messagesWith(c.said) == 1
                     && bench.said.messagesWith(": left as it is (--leave_stuck)") == 1,
                   "%s: once, and that it is left as it is",
                   c.said);
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECKF(bench.probe.resets == 0 && bench.probe.halted == c.halted,
                   "%s: not reset (%u)",
                   c.said,
                   bench.probe.resets);
        }
    }

    void noStallWhenTheWordMoves() {
        Bench bench;
        addChipWords(bench);
        bench.log(1);
        bench.start(
          "RP2350_M33_0",
          uc_log::printer::ReaderOptions{
            .stall = uc_log::printer::StallSignature{{{chipWords, 0x3, 0x3}},
                                                     {JLink::MemoryWrite{chipWords + 8, 1}}}
        });
        CHECK(bench.logged(1), "a session runs");
        std::atomic<bool> toggling{true};
        Clock::Thread     toggler{[&]() {   // set now and then: a running image's busy flag
            for(std::uint32_t i = 0; toggling; ++i) {
                {
                    std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                    bench.probe.setWord(chipWords, (i % 4) == 0 ? 0x3U : 0x0U);
                }
                Clock::sleep_for(3ms);
            }
        }};
        Clock::sleep_for(5s);
        toggling = false;
        toggler.join();
        CHECK(!bench.said.anyMessage("the target is stalled")
                && !wordWritten(bench, chipWords + 8, 1),
              "a word set only now and then is no stall, nothing written");
    }

    // A core in lockup: DHCSR.S_LOCKUP through the probe, or halted at the Armv8-M lockup address (DDI0553B.y B3.33):
    // said and reset by the printer through the probe. A core halted at an ordinary PC is no lockup.
    void lockupThroughTheProbe() {
        {
            Bench bench;
            bench.log(1);
            bench.start();
            CHECK(bench.logged(1), "a session runs");
            {
                std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                bench.probe.lockedUp = true;
            }
            CHECK(waitFor([&] { return bench.said.anyMessage("in lockup"); }, 8s),
                  "S_LOCKUP: said");
            CHECK(waitFor(
                    [&] {
                        std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                        return bench.probe.resets != 0;
                    },
                    5s),
                  "and reset through the probe");
        }
        {
            Bench bench;
            bench.log(1);
            bench.start();
            CHECK(bench.logged(1), "a session runs");
            {
                std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                bench.probe.halted        = true;
                bench.probe.registers[15] = 0xEFFF'FFFEU;
            }
            CHECK(waitFor([&] { return bench.said.anyMessage("in lockup"); }, 8s),
                  "halted at the Armv8-M lockup address: said too");
        }
        {
            Bench bench;
            bench.log(1);
            bench.start();
            CHECK(bench.logged(1), "a session runs");
            {
                std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
                bench.probe.halted        = true;
                bench.probe.registers[15] = 0x1000'0222U;
            }
            Clock::sleep_for(4s);
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(!bench.said.anyMessage("in lockup") && bench.probe.resets == 0
                    && bench.probe.halted,
                  "halted at an ordinary PC: no lockup, left alone");
        }
    }

    // A core halted by someone else (another client of the probe, a guest debugger): captured once as a status error
    // with its registers and the top of its stack, the session kept; running again, the log goes on.
    void haltCapturedThroughTheProbe() {
        Bench bench;
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        auto const sessions = bench.reader->sessionCount();
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.setWord(ramBase + 0x600, 0x0302'0100);
            bench.probe.setWord(ramBase + 0x604, 0x0706'0504);
            bench.probe.registers[13] = ramBase + 0x600;
            bench.probe.registers[15] = 0x1000'0223U;
            bench.probe.halted        = true;
        }
        CHECK(waitFor([&] { return bench.said.anyMessage("core halted"); }, 4s),
              "the halt captured as a status message");
        Clock::sleep_for(1s);
        CHECK(bench.said.messagesWith("core halted") == 1,
              "one message per halt, not one per look");
        CHECK(bench.said.anyMessage("pc=0x10000223") && bench.said.anyMessage("sp=0x20001600")
                && bench.said.anyMessage("stack: 03020100 07060504"),
              "the core's registers and the top of its stack");
        CHECK(waitFor([&] { return bench.reader->isHalted(); }, 1s), "isHalted()");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            CHECK(bench.probe.resets == 0 && bench.probe.halted,
                  "left halted: nobody's halt is undone");
            bench.probe.halted = false;
        }
        bench.log(2);
        CHECK(bench.logged(3), "running again: the log goes on");
        CHECK(bench.reader->sessionCount() == sessions, "in the same session");
    }

    // A reset from outside that ends in the boot ROM's NMI handler, halted at its BKPT (an RCP fault in the RP2350's
    // boot path, halting debug on): the printer waits for the block, finds the core halted in its NMI handler with
    // nobody's halt asked for, says so and resets it through the probe; the image boots and logs again.
    void nmiHaltWhileWaitingThroughTheProbe() {
        Bench bench;
        bench.log(1);
        bench.start();
        CHECK(bench.logged(1), "a session runs");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.onReset
              = [&bench](HostWire::Reset const&) {   // the printer's reset: the image boots
                    bench.probe.halted = false;
                    bench.rtt.writeId();
                    bench.rtt.reinit(epochAt);
                    bench.rtt.produce(0, frame(0));
                };
            bench.rtt.clearId();
            bench.probe.coreReset();
            bench.probe.halted        = true;
            bench.probe.registers[15] = 0x2f8U;
            bench.probe.registers[16] = 0x0100'0002U;   // xPSR: IPSR 2, the NMI
        }
        CHECK(
          waitFor([&] { return bench.said.anyMessage("halted in its NMI handler (exception 2"); },
                  8s),
          "the core halted in its NMI handler: said");
        CHECK(bench.logged(2, 8s), "reset by the printer through the probe, the image logs again");
        std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
        CHECK(bench.probe.resets == 1, "one reset");
    }

    // The firmware check's flash reads wait for the chip's flash-ready words (the boot ROM may drive the flash), read
    // through the probe; once they hold, the read goes through.
    void flashReadyGateThroughTheProbe() {
        Bench bench;
        addChipWords(bench);
        constexpr std::uint32_t flashAtGate = 0x1000'0000;
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.addRegion(flashAtGate, 0x100);
            bench.probe.setWord(flashAtGate, 0x5a5a'5a5a);
            bench.probe.setWord(chipWords, 0x0000'0001);   // not ready: the words below do not hold
        }
        std::atomic<int>  results{0};
        std::atomic<bool> readOk{false};
        std::atomic<bool> sawFlash{false};
        bench.sessionStart
          = [&](uc_log::printer::DirectMemoryRead const& read, uc_log::printer::LeaveCheck const&) {
                std::array<std::byte, 16> b{};
                readOk   = read(flashAtGate, b);
                sawFlash = b[0] == std::byte{0x5a};
                ++results;
            };
        bench.log(1);
        bench.start("RP2350_M33_0",
                    uc_log::printer::ReaderOptions{.flashReady = {{chipWords, 0x5, 0x0}}});
        Clock::sleep_for(600ms);
        CHECK(results.load() == 0, "no flash read while the chip's flash-ready words do not hold");
        {
            std::scoped_lock<std::mutex> const lock{bench.probe.mutex};
            bench.probe.setWord(chipWords, 0x0000'0000);
        }
        CHECK(waitFor([&] { return results.load() >= 1; }, 8s), "the check reads once they hold");
        CHECK(readOk.load() && sawFlash.load(), "and sees the flash");
        CHECK(bench.logged(1), "the session logs");
    }

    void resetBehindALostConnectionEndsTheSession() { resetBehindALostConnection(false); }

    void resetBehindALostConnectionKeptSession() { resetBehindALostConnection(true); }

}   // namespace
}   // namespace probe_reader

int main(int    argc,
         char** argv) {
    uc_log::printer::VirtualTime const virtualTime;
    namespace t = probe_reader;
    return uc_log::test::run(
      argc,
      argv,
      {
        {                      "logThroughTheProbe",                       t::logThroughTheProbe},
        {              "fullRingCutThroughTheProbe",               t::fullRingCutThroughTheProbe},
        {             "backlogOfAPlaceExpectsNoCut",              t::backlogOfAPlaceExpectsNoCut},
        {                      "announcedBlockTold",                       t::announcedBlockTold},
        {                        "readByThePrinter",                         t::readByThePrinter},
        {                      "bootSeenByTheProbe",                       t::bootSeenByTheProbe},
        {                              "sessionEnd",                               t::sessionEnd},
        {                             "twoPrinters",                              t::twoPrinters},
        {                          "targetRequests",                           t::targetRequests},
        {                       "resetByThePrinter",                        t::resetByThePrinter},
        {                          "noLineSaidOnce",                           t::noLineSaidOnce},
        {                        "resetFromOutside",                         t::resetFromOutside},
        { "resetFromOutsideBehindAnUnfinishedDrain",  t::resetFromOutsideBehindAnUnfinishedDrain},
        {      "resetFromOutsideWhileTheStreamLags",       t::resetFromOutsideWhileTheStreamLags},
        {                "statusAskedAtTheHaltLook",                 t::statusAskedAtTheHaltLook},
        {           "fewRequestsWhileTheRingIsBusy",            t::fewRequestsWhileTheRingIsBusy},
        {       "resetFromOutsideBehindAWholeDrain",        t::resetFromOutsideBehindAWholeDrain},
        {   "resetAtTheOpenBehindAnUnfinishedDrain",    t::resetAtTheOpenBehindAnUnfinishedDrain},
        {               "connectionGoneBehindAHole",                t::connectionGoneBehindAHole},
        {           "resetWithTheBlockGoneToldOnce",            t::resetWithTheBlockGoneToldOnce},
        {                           "connectionCut",                            t::connectionCut},
        {                  "awayWhileTheTargetLogs",                   t::awayWhileTheTargetLogs},
        {                        "probeGoneAndBack",                         t::probeGoneAndBack},
        {                    "askedForAnotherBoard",                     t::askedForAnotherBoard},
        {                                   "onUsb",                                    t::onUsb},
        {                              "anotherWay",                               t::anotherWay},
        {                       "noControlBlockYet",                        t::noControlBlockYet},
        {                    "coreHeldWhileWaiting",                     t::coreHeldWhileWaiting},
        {                    "flashThroughTheProbe",                     t::flashThroughTheProbe},
        {                            "flashRetried",                             t::flashRetried},
        {           "flashAskedInTheReconnectPause",            t::flashAskedInTheReconnectPause},
        {               "flashSeenByAnotherPrinter",                t::flashSeenByAnotherPrinter},
        {                    "flashByAnotherClient",                     t::flashByAnotherClient},
        {              "flashFailedByAnotherClient",               t::flashFailedByAnotherClient},
        {        "flashFailedLetRunByAnotherClient",         t::flashFailedLetRunByAnotherClient},
        {                 "stopWhileAnotherFlashes",                  t::stopWhileAnotherFlashes},
        {                             "unknownChip",                              t::unknownChip},
        {                          "waitByTheProbe",                           t::waitByTheProbe},
        {                        "sampleByTheProbe",                         t::sampleByTheProbe},
        {                        "placeKeptInAFile",                         t::placeKeptInAFile},
        {                    "placeClosedByLeaving",                     t::placeClosedByLeaving},
        {                   "placeKeptAcrossAFlash",                    t::placeKeptAcrossAFlash},
        {                 "cutRecordWithoutItsRest",                  t::cutRecordWithoutItsRest},
        {                      "cutRecordThenABoot",                       t::cutRecordThenABoot},
        {                          "probeRestarted",                           t::probeRestarted},
        {                         "probeHealthSaid",                          t::probeHealthSaid},
        {                          "heldByTheProbe",                           t::heldByTheProbe},
        {                           "killedPrinter",                            t::killedPrinter},
        {                   "placeBehindTheLogFile",                    t::placeBehindTheLogFile},
        {                     "freedWithoutAStream",                      t::freedWithoutAStream},
        {                       "freedWhileReading",                        t::freedWhileReading},
        {                   "freedBeforeThePrinter",                    t::freedBeforeThePrinter},
        {                                "notFreed",                                 t::notFreed},
        {                  "lostByThePrintersReset",                   t::lostByThePrintersReset},
        {                      "keptBootsNotUnread",                       t::keptBootsNotUnread},
        {                   "lateUnreadSaidExactly",                    t::lateUnreadSaidExactly},
        {                    "bootsBetweenPrinters",                     t::bootsBetweenPrinters},
        {             "probeRestartHandsEverything",              t::probeRestartHandsEverything},
        {         "announcedResetClosesForThePause",          t::announcedResetClosesForThePause},
        {                "resetWhileTheDrainGoesOn",                 t::resetWhileTheDrainGoesOn},
        {                   "placeClosedInThePause",                    t::placeClosedInThePause},
        {        "resetBackWhileEveryBootAnnounces",         t::resetBackWhileEveryBootAnnounces},
        {             "cutBehindASessionsBeginning",              t::cutBehindASessionsBeginning},
        {           "resetBetweenTheLookAndTheOpen",            t::resetBetweenTheLookAndTheOpen},
        {               "ownResetIsTheSessionsBoot",                t::ownResetIsTheSessionsBoot},
        {               "ownResetWhileAnotherReads",                t::ownResetWhileAnotherReads},
        {               "ownFlashIsTheSessionsBoot",                t::ownFlashIsTheSessionsBoot},
        {         "noAnswerFromASourceEndedAtABoot",          t::noAnswerFromASourceEndedAtABoot},
        {                    "resetAskedInThePause",                     t::resetAskedInThePause},
        {                    "flashAskedInThePause",                     t::flashAskedInThePause},
        {                 "stoppedInThePausedCheck",                  t::stoppedInThePausedCheck},
        {               "pausedPlaceOfAnotherImage",                t::pausedPlaceOfAnotherImage},
        {             "flashOverAnotherImagesPlace",              t::flashOverAnotherImagesPlace},
        {                    "flashFirstCountsAnew",                     t::flashFirstCountsAnew},
        {"resetBehindALostConnectionEndsTheSession", t::resetBehindALostConnectionEndsTheSession},
        {   "resetBehindALostConnectionKeptSession",    t::resetBehindALostConnectionKeptSession},
        {                    "stallThroughTheProbe",                     t::stallThroughTheProbe},
        {                          "stuckLeftAlone",                           t::stuckLeftAlone},
        {                         "lockupLeftAlone",                          t::lockupLeftAlone},
        {            "stuckAtTheFlashGateLeftAlone",             t::stuckAtTheFlashGateLeftAlone},
        {                 "noStallWhenTheWordMoves",                  t::noStallWhenTheWordMoves},
        {                   "lockupThroughTheProbe",                    t::lockupThroughTheProbe},
        {             "haltCapturedThroughTheProbe",              t::haltCapturedThroughTheProbe},
        {           "flashReadyGateThroughTheProbe",            t::flashReadyGateThroughTheProbe},
        {      "nmiHaltWhileWaitingThroughTheProbe",       t::nmiHaltWhileWaitingThroughTheProbe},
    });
}
