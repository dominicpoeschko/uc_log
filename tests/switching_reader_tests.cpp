// The reader in front of the printer's two backends (printer/SwitchingReader.hpp) on readers that are fakes: a change
// to the other kind of probe and back, while a flash runs, with a probe that is not there, asked for again meanwhile;
// what stays across it (counts, the reset type, the no-log timeout); and the list of the probes of both kinds, with
// SEGGER's DLL never asked from two threads. Every wait is on the printer's virtual clock.
#include "support/Check.hpp"
#include "support/CheckFmt.hpp"
#include "uc_log/detail/Lifetimebound.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/MessageLog.hpp"
#include "uc_log/printer/ProbeInUse.hpp"
#include "uc_log/printer/ReaderPort.hpp"
#include "uc_log/printer/SwitchingReader.hpp"
#include "uc_log/printer/TargetOp.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <fmt/format.h>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace std::chrono_literals;
using namespace uc_log::printer;
using Settings  = TargetPort::ConnectionSettings;
using ProbeList = TargetPort::ProbeList;

// What the fakes saw, for the case that made them.
struct Bench {
    std::mutex                mutex;
    std::vector<std::string>  events;       // mutex
    std::vector<std::uint8_t> resetTypes;   // mutex: what each reader was made with
    std::atomic<int>          alive{};      // readers
    std::atomic<int>          mostAlive{};
    std::atomic<int>  inJLink{};   // threads in SEGGER's DLL, a J-Link reader's life included
    std::atomic<bool> twoInJLink{};
    std::atomic<int>  kvasirLists{};
    std::atomic<int>  failMakes{};   // that many next readers cannot be made
    std::atomic<bool> kvasirRefused{};
    std::atomic<bool> flashEnds{true};          // a flash in a reader ends (after flashTime)
    std::chrono::milliseconds leaveTime{200};   // how long a reader takes to end
    std::chrono::milliseconds jlinkListTime{300};
    MessageLog                messages;

    void event(std::string text) {
        std::scoped_lock<std::mutex> const lock{mutex};
        events.push_back(std::move(text));
    }

    std::size_t count(std::string_view text) {
        std::scoped_lock<std::mutex> const lock{mutex};
        return static_cast<std::size_t>(std::ranges::count(events, text));
    }

    std::vector<std::string> all() {
        std::scoped_lock<std::mutex> const lock{mutex};
        return events;
    }

    std::uint8_t lastResetType() {
        std::scoped_lock<std::mutex> const lock{mutex};
        return resetTypes.back();
    }

    void enterJLink() {
        if(++inJLink > 1) { twoInJLink = true; }
    }

    bool said(std::string_view needle) {
        auto const last = messages.newest(100);
        return std::ranges::any_of(last, [&](auto const& m) { return m.text.contains(needle); });
    }
};

constexpr auto flashTime = 1000ms;

class FakeReader final : public BackendReader {
public:
    FakeReader(Bench& bench    UC_LOG_LIFETIMEBOUND,
               Settings const& settings)
      : bench_{bench}
      , backend_{settings.backend} {
        if(backend_ == Backend::jlink) { bench_.enterJLink(); }
        int const now    = ++bench_.alive;
        bench_.mostAlive = std::max(bench_.mostAlive.load(), now);
        bench_.event(fmt::format("made {} {}", nameOf(backend_), settings.probe));
    }

    FakeReader(FakeReader const&)            = delete;
    FakeReader& operator=(FakeReader const&) = delete;

    ~FakeReader() override {
        bench_.event(fmt::format("gone {}", nameOf(backend_)));
        --bench_.alive;
        if(backend_ == Backend::jlink) { --bench_.inJLink; }
    }

    void leave() override {
        bench_.event(fmt::format("leave {}", nameOf(backend_)));
        Clock::sleep_for(bench_.leaveTime);
        left_ = true;
    }

    Result accessTarget(std::span<TargetOp const> ops,
                        std::chrono::milliseconds /*timeout*/) override {
        CHECK(!left_, "nobody asks a reader that has ended");
        Clock::sleep_for(50ms);
        return Result{std::vector<std::vector<std::byte>>(ops.size())};
    }

    std::expected<void,
                  std::string>
    flashAndWait(std::chrono::milliseconds    timeout,
                 std::function<bool()> const& cancelled) override {
        bench_.event("flash");
        auto const began = Clock::now();
        while(Clock::now() < began + timeout) {
            if(bench_.flashEnds && Clock::now() >= began + flashTime) { return {}; }
            if(cancelled && cancelled()) { return std::unexpected{std::string{"cancelled"}}; }
            Clock::sleep_for(20ms);
        }
        return std::unexpected{std::string{"timed out"}};
    }

    std::expected<void,
                  std::string>
    resetAndWait(std::chrono::milliseconds /*timeout*/,
                 std::function<bool()> const& /*cancelled*/,
                 bool /*line*/) override {
        bench_.event("reset and wait");
        return {};
    }

    [[nodiscard]] bool isRamImage() const override { return false; }

    [[nodiscard]] std::uint64_t rttBytes() const override { return 100; }

    [[nodiscard]] std::string_view toolName() const override { return nameOf(backend_); }

    [[nodiscard]] std::optional<ProbeInUse> probeInUse() const override {
        return ProbeInUse{.backend = backend_, .serial = backend_ == Backend::probe ? 2U : 1U};
    }

    [[nodiscard]] LinkStatus linkStatus() const override { return {.isRunning = left_ ? 0 : 1}; }

    [[nodiscard]] bool isHalted() const override { return false; }

    [[nodiscard]] bool isFlashing() const override { return false; }

    [[nodiscard]] std::uint64_t sessionCount() const override { return 3; }

    void flash() override { bench_.event("flash asked"); }

    void resetTarget() override { bench_.event("reset asked"); }

    void resetJLink() override { bench_.event("probe reset asked"); }

    void refreshProbes(ProbeKinds /*kinds*/) override {
        bench_.event("the reader lists");
        ++version_;
    }

    [[nodiscard]] ProbeList getProbes() const override {
        return {.probes = {{.serialNumber = 11,
                            .product      = "J-Link",
                            .nickName     = "by the reader",
                            .onUsb        = true,
                            .kvasir       = false}},
                .notes  = {}};
    }

    [[nodiscard]] std::uint64_t getProbesVersion() const override { return version_; }

    void setConnection(ConnectionSettings settings) override {
        bench_.event(fmt::format("connect {} {}", nameOf(settings.backend), settings.probe));
    }

    void setNoLogTimeout(std::uint32_t seconds) override {
        bench_.event(fmt::format("no-log timeout {}", seconds));
    }

private:
    Bench&                     bench_;
    Backend                    backend_;
    std::atomic<bool>          left_{};
    std::atomic<std::uint64_t> version_{};
};

SwitchingReader::Parts partsOf(Bench& bench) {
    return {.make = [&bench](Settings const& settings,
                             std::uint8_t    resetType) -> std::unique_ptr<BackendReader> {
                if(bench.failMakes > 0) {
                    --bench.failMakes;
                    throw std::runtime_error{"no thread for it"};
                }
                {
                    std::scoped_lock<std::mutex> const lock{bench.mutex};
                    bench.resetTypes.push_back(resetType);
                }
                return std::make_unique<FakeReader>(bench, settings);
            },
            .refused =
              [&bench](Backend backend) {
                  return backend == Backend::probe && bench.kvasirRefused
                         ? std::string{"another chip"}
                         : std::string{};
              },
            .listJLinks =
              [&bench] {
                  bench.enterJLink();
                  bench.event("the lister lists");
                  Clock::sleep_for(bench.jlinkListTime);
                  --bench.inJLink;
                  return ProbeList{.probes = {{.serialNumber = 12,
                                               .product      = "J-Link",
                                               .nickName     = "by the lister",
                                               .onUsb        = true,
                                               .kvasir       = false}},
                                   .notes  = {}};
              },
            .listKvasir =
              [&bench] {
                  ++bench.kvasirLists;
                  Clock::sleep_for(1000ms);
                  return ProbeList{.probes = {{.serialNumber = 21,
                                               .product      = "Kvasir probe",
                                               .nickName     = "k",
                                               .onUsb        = false,
                                               .kvasir       = true}},
                                   .notes  = {"no USB here"}};
              }};
}

Settings jlink(std::string probe = {}) {
    return {.backend = Backend::jlink, .by = ConnectBy::usb, .host = {}, .probe = std::move(probe)};
}

Settings kvasir(std::string probe = {}) {
    return {.backend = Backend::probe,
            .by      = ConnectBy::search,
            .host    = {},
            .probe   = std::move(probe)};
}

template<typename Predicate>
bool waitFor(Predicate&&               predicate,
             std::chrono::milliseconds timeout = 10s) {
    auto const until = Clock::now() + timeout;
    while(Clock::now() < until) {
        if(predicate()) { return true; }
        Clock::sleep_for(5ms);
    }
    return predicate();
}

bool on(SwitchingReader const& reader,
        Backend                backend) {
    auto const now = reader.inUse();
    return now.connection.backend == backend && now.probe && now.probe->backend == backend;
}

// J-Link -> Kvasir probe -> J-Link: one reader at a time, the old one ended before the next is made
void thereAndBack() {
    VirtualTime const time;
    Bench             bench;
    SwitchingReader   reader{partsOf(bench), bench.messages, jlink("left")};
    CHECK(on(reader, Backend::jlink) && reader.toolName() == "J-Link", "starts on the J-Link");
    reader.setConnection(kvasir("bench"));
    CHECK(waitFor([&] { return on(reader, Backend::probe); }), "on the Kvasir probe");
    CHECK(reader.toolName() == "Kvasir probe" && reader.linkStatus().isRunning != 0,
          "named and read as what is in use");
    reader.setConnection(jlink("right"));
    CHECK(waitFor([&] { return on(reader, Backend::jlink); }), "and back on a J-Link");
    CHECK_EQ(bench.all(),
             (std::vector<std::string>{"made J-Link left",
                                       "leave J-Link",
                                       "gone J-Link",
                                       "made Kvasir probe bench",
                                       "leave Kvasir probe",
                                       "gone Kvasir probe",
                                       "made J-Link right"}),
             "each one left and gone before the next is made");
    CHECK_EQ(bench.mostAlive.load(), 1, "never two readers");
    CHECK(reader.sessionCount() == 9 && reader.rttBytes() == 300,
          "the counts go on: three sessions and 100 bytes of each of three readers");
}

// another probe of the same kind is the reader's own to change to
void sameKind() {
    VirtualTime const time;
    Bench             bench;
    SwitchingReader   reader{partsOf(bench), bench.messages, jlink("left")};
    reader.setConnection(jlink("right"));
    Clock::sleep_for(500ms);
    CHECK_EQ(bench.all(),
             (std::vector<std::string>{"made J-Link left", "connect J-Link right"}),
             "the reader connects anew, nothing is left");
    CHECK(reader.inUse().connection.probe == "right", "told as the connection now");
}

// ... and a flash that is waited for is not done on the next board: it ends first, and what is asked meanwhile is refused
void sameKindDuringAFlash() {
    VirtualTime const time;
    Bench             bench;
    bench.flashEnds = false;
    SwitchingReader reader{partsOf(bench), bench.messages, jlink("left")};
    CHECK_EQ(reader.inUse().changes, 0U, "the command line's");
    std::string   flashed;
    Clock::Thread flasher{[&] {
        auto const r = reader.flashAndWait(90s, {});
        flashed      = r ? "ok" : r.error();
    }};
    CHECK(waitFor([&] { return bench.count("flash") == 1; }), "a flash is waited for");
    reader.setConnection(jlink("right"));
    CHECK(!reader.flashAndWait(2s, {}).has_value(), "another one behind the change: refused");
    flasher.join();
    CHECK(flashed.contains("changes to another debug probe"), "the one that waited has ended");
    CHECK(waitFor([&] { return bench.count("connect J-Link right") == 1; }), "then it connects");
    CHECK_EQ(bench.count("flash"), std::size_t{1}, "one flash, and that on the first board");
    CHECK_EQ(reader.inUse().changes, 1U, "a client sees that it is another connection");
    reader.setConnection(jlink("right"));
    CHECK(waitFor([&] { return bench.count("connect J-Link right") == 2; }), "connected anew");
    CHECK_EQ(reader.inUse().changes, 1U, "to the same one: no change");
}

// what a person chose for the resets and the reconnect holds on the next reader
void choicesCarried() {
    VirtualTime const             time;
    Bench                         bench;
    SwitchingReader               reader{partsOf(bench), bench.messages, jlink()};
    std::array<TargetOp, 1> const ops{target_op::SetResetType{2}};
    CHECK(reader.accessTarget(ops, 2s).has_value(), "the reset type is set");
    reader.setNoLogTimeout(42);
    reader.setConnection(kvasir());
    CHECK(waitFor([&] { return on(reader, Backend::probe); }), "on the Kvasir probe");
    CHECK_EQ(static_cast<int>(bench.lastResetType()), 2, "made with the reset type chosen");
    CHECK_EQ(bench.count("no-log timeout 42"), std::size_t{2}, "and told the no-log timeout");
}

// who waits for a flash comes back at once, and what is asked meanwhile is refused with a sentence, never held
void duringAFlash() {
    VirtualTime const time;
    Bench             bench;
    bench.flashEnds = false;
    SwitchingReader  reader{partsOf(bench), bench.messages, jlink()};
    std::string      flashed;
    std::atomic<int> done{};
    Clock::Thread    flasher{[&] {
        auto const r = reader.flashAndWait(90s, {});
        flashed      = r ? "ok" : r.error();
        ++done;
    }};
    CHECK(waitFor([&] { return bench.count("flash") == 1; }), "a flash is waited for");
    auto const began = Clock::now();
    reader.setConnection(kvasir());
    std::array<TargetOp, 1> const ops{target_op::Halt{}};
    auto const                    halted = reader.accessTarget(ops, 2s);
    CHECK(!halted && halted.error().contains("changes to another debug probe"),
          "a request during the change: refused, and why");
    CHECK(!reader.resetAndWait(2s, {}, false).has_value(), "a reset too");
    reader.flash();
    CHECK(bench.said("not flashed: the printer changes to another debug probe"),
          "one nobody waits for is said");
    CHECK(Clock::now() - began < 100ms, "and none of them waits");
    CHECK(waitFor([&] { return on(reader, Backend::probe); }), "then the change is made");
    CHECK(Clock::now() - began < 1s, "not after the flash's 90 s");
    flasher.join();
    CHECK(done == 1 && flashed.contains("changes to another debug probe"),
          "who waited for the flash hears why it is over");
    CHECK_EQ(bench.count("flash asked"),
             std::size_t{0},
             "no request reached a reader on its way out");
    CHECK(reader.accessTarget(ops, 2s).has_value(), "the new reader answers again");
}

// the last connection asked for counts, whatever a change is at
void askedAgainMeanwhile() {
    VirtualTime const time;
    Bench             bench;
    bench.leaveTime = 2s;
    SwitchingReader reader{partsOf(bench), bench.messages, jlink("left")};
    reader.setConnection(kvasir("a"));
    Clock::sleep_for(500ms);   // the J-Link reader is ending
    CHECK_EQ(reader.linkStatus().isRunning, 1, "the window still sees the reader that ends");
    CHECK(on(reader, Backend::jlink) && reader.inUse().connection.probe == "left",
          "which is the connection until it is gone");
    reader.setConnection(kvasir("b"));
    reader.setConnection(jlink("right"));
    CHECK(waitFor([&] { return bench.count("made J-Link right") == 1; }),
          "back to a J-Link before the Kvasir probe was reached");
    CHECK(on(reader, Backend::jlink), "in use");
    CHECK(bench.count("made Kvasir probe a") == 0 && bench.count("made Kvasir probe b") == 0,
          "the ones asked for in between are not connected to");
}

// a reader that cannot be made is tried again, and the way back stays open
void notMadeAtOnce() {
    VirtualTime const time;
    Bench             bench;
    SwitchingReader   reader{partsOf(bench), bench.messages, jlink("left")};
    bench.failMakes = 2;
    reader.setConnection(kvasir("a"));
    CHECK(waitFor([&] { return bench.said("no reader for the Kvasir probe: no thread for it"); }),
          "said");
    CHECK(!reader.inUse().probe && reader.inUse().connection.backend == Backend::probe,
          "meanwhile no probe is in use");
    CHECK(waitFor([&] { return on(reader, Backend::probe); }), "it comes by itself");
    CHECK_EQ(bench.count("made Kvasir probe a"), std::size_t{1}, "the one asked for");
    bench.failMakes = 1000;
    reader.setConnection(jlink("right"));
    CHECK(waitFor([&] { return bench.said("no reader for the J-Link"); }), "a J-Link's too");
    bench.failMakes = 0;
    reader.setConnection(kvasir("b"));
    CHECK(waitFor([&] { return bench.count("made Kvasir probe b") == 1; }), "back to the first");
}

// a kind the printer cannot use is no change at all
void refusedKind() {
    VirtualTime const time;
    Bench             bench;
    bench.kvasirRefused = true;
    SwitchingReader reader{partsOf(bench), bench.messages, jlink("left")};
    reader.setConnection(kvasir());
    Clock::sleep_for(500ms);
    CHECK(on(reader, Backend::jlink) && bench.count("leave J-Link") == 0, "it stays where it is");
    CHECK(bench.said("the connection stays as it is: another chip"), "and says why");
    CHECK(reader.backendRefused(Backend::probe) == "another chip"
            && reader.backendRefused(Backend::jlink).empty(),
          "the window knows it beforehand");
}

std::vector<std::string> names(ProbeList const& list) {
    std::vector<std::string> out;
    out.reserve(list.probes.size());
    for(auto const& p : list.probes) { out.push_back(p.nickName); }
    return out;
}

// both kinds, whichever is in use; the J-Links by the reader that has the DLL, else by the lister
void bothListed() {
    VirtualTime const time;
    Bench             bench;
    SwitchingReader   reader{partsOf(bench), bench.messages, jlink()};
    CHECK(reader.getProbes().probes.empty(), "nothing before the first look");
    auto version = reader.getProbesVersion();
    reader.refreshProbes(TargetPort::ProbeKinds::all);
    CHECK(waitFor([&] { return reader.getProbes().probes.size() == 2; }), "both");
    CHECK_EQ(names(reader.getProbes()),
             (std::vector<std::string>{"by the reader", "k"}),
             "on a J-Link: the J-Links by its reader, the Kvasir probes all the same");
    CHECK_EQ(reader.getProbes().notes,
             (std::vector<std::string>{"no USB here"}),
             "what could not be looked for");
    CHECK(reader.getProbesVersion() > version, "the version moved");
    CHECK(bench.said("found 1 Kvasir probe"), "a list a person asked for is said");

    reader.setConnection(kvasir());
    CHECK(waitFor([&] { return on(reader, Backend::probe); }), "on the Kvasir probe");
    CHECK_EQ(names(reader.getProbes()),
             (std::vector<std::string>{"by the reader", "k"}),
             "a change loses none");
    version = reader.getProbesVersion();
    reader.refreshProbes(TargetPort::ProbeKinds::all);
    CHECK(waitFor([&] { return names(reader.getProbes()).front() == "by the lister"; }),
          "on a Kvasir probe: the J-Links by the lister");
    CHECK(reader.getProbesVersion() > version, "told");
    CHECK(!bench.twoInJLink, "one thread at a time in the DLL");
}

// the page's own look every few seconds: no J-Links (their search holds the log up), and nothing said
void kvasirAlone() {
    VirtualTime const time;
    Bench             bench;
    SwitchingReader   reader{partsOf(bench), bench.messages, jlink()};
    reader.refreshProbes(TargetPort::ProbeKinds::kvasir);
    CHECK(waitFor([&] { return reader.getProbes().probes.size() == 1; }), "the Kvasir probes");
    CHECK(bench.count("the reader lists") == 0 && bench.count("the lister lists") == 0,
          "no J-Link looked for");
    CHECK(!bench.said("found"), "nothing said");
}

// a change to a J-Link while the lister is in the DLL waits for it; a list asked for during the change is made
void listAndChange() {
    VirtualTime const time;
    Bench             bench;
    bench.jlinkListTime = 3s;
    SwitchingReader reader{partsOf(bench), bench.messages, kvasir()};
    reader.refreshProbes(TargetPort::ProbeKinds::all);
    CHECK(waitFor([&] { return bench.count("the lister lists") == 1; }),
          "the lister is in the DLL");
    reader.setConnection(jlink());
    Clock::sleep_for(1s);
    CHECK(bench.count("gone Kvasir probe") == 1 && bench.count("made J-Link ") == 0,
          "no J-Link reader beside it");
    reader.refreshProbes(TargetPort::ProbeKinds::all);
    CHECK(waitFor([&] { return on(reader, Backend::jlink); }), "then it is made");
    CHECK(waitFor([&] { return bench.count("the reader lists") == 1; }),
          "and lists what was asked for meanwhile");
    CHECK(!bench.twoInJLink, "one thread at a time in the DLL");
}

// the printer's end in the middle of everything: no hang, no reader left
void endMeanwhile() {
    VirtualTime const time;
    Bench             bench;
    {
        SwitchingReader reader{partsOf(bench), bench.messages, jlink()};
        reader.refreshProbes(TargetPort::ProbeKinds::all);
        reader.setConnection(kvasir());
        Clock::sleep_for(50ms);
    }
    CHECK_EQ(bench.alive.load(), 0, "every reader is gone");
    CHECK_EQ(bench.count("made Kvasir probe "), std::size_t{0}, "and no new one was made");
    { SwitchingReader const reader{partsOf(bench), bench.messages, kvasir()}; }
    CHECK_EQ(bench.count("leave Kvasir probe"),
             std::size_t{0},
             "the printer's end is no leaving: the place in the probe's stream stays");
}
}   // namespace

int main(int    argc,
         char** argv) {
    return uc_log::test::run(argc,
                             argv,
                             {
                               {        "thereAndBack",         thereAndBack},
                               {            "sameKind",             sameKind},
                               {"sameKindDuringAFlash", sameKindDuringAFlash},
                               {      "choicesCarried",       choicesCarried},
                               {        "duringAFlash",         duringAFlash},
                               { "askedAgainMeanwhile",  askedAgainMeanwhile},
                               {       "notMadeAtOnce",        notMadeAtOnce},
                               {         "refusedKind",          refusedKind},
                               {          "bothListed",           bothListed},
                               {         "kvasirAlone",          kvasirAlone},
                               {       "listAndChange",        listAndChange},
                               {        "endMeanwhile",         endMeanwhile}
    });
}
