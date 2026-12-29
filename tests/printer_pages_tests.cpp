// The front-end-neutral pages of the printer and the inspector (PrinterPages.hpp, InspectorPages.hpp,
// InspectorText.hpp): their rows, what a button on them does, a body appended to another, the gauge, a watched value,
// a long name shortened, the health records, a trace ring's table, the watches. No window, no clock: the times are
// given. The profile page: profile_page_tests.
#include "support/Check.hpp"
#include "support/CheckFmt.hpp"
#include "uc_log/printer/InspectorPages.hpp"
#include "uc_log/printer/InspectorText.hpp"
#include "uc_log/printer/PrinterPages.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

using namespace uc_log::printer;

namespace {

std::string rowText(PanelRow const& row) {
    std::string out;
    for(auto const& p : row) { out += p.text; }
    return out;
}

bool has(Page const&      p,
         std::string_view text) {
    for(auto const& box : p.boxes) {
        if(box.legend.contains(text)) { return true; }
        for(auto const& r : box.rows) {
            if(rowText(r).contains(text)) { return true; }
        }
    }
    return false;
}

// the action of the first button (the page's tools, then its boxes) whose text holds `text`
std::optional<WindowAction> actionOf(Page const&      p,
                                     std::string_view text) {
    for(auto const& part : p.tools) {
        if(part.action != 0 && part.text.contains(text)) { return p.actions.at(part.action - 1U); }
    }
    for(auto const& box : p.boxes) {
        for(auto const& r : box.rows) {
            for(auto const& part : r) {
                if(part.action != 0 && part.text.contains(text)) {
                    return p.actions.at(part.action - 1U);
                }
            }
        }
    }
    return std::nullopt;
}

PrinterFacts facts() {
    PrinterFacts f;
    f.tool                    = "J-Link";
    f.model.controlSocketPath = "/run/a/control.sock";
    f.model.controlEnabled    = true;
    f.model.controlStatus     = SocketPortStatus::active;
    f.model.controlClients    = 1;
    f.model.bindAddress       = "0.0.0.0";
    f.model.logFilePath       = "/logs/a.rttlog";
    f.model.logFileStatus     = LogFileStatus::error;
    f.model.duplexBasePort    = 34600;
    DuplexChannelInfo d;
    d.ordinal      = 0;
    d.name         = "shell";
    d.port         = 34600;
    d.status       = SocketPortStatus::active;
    d.connected    = true;
    d.bytesDropped = 2048;
    f.duplex.push_back(d);
    TargetPort::Probe p;
    p.serialNumber = 123;
    p.product      = "J-Link";
    p.nickName     = "left";
    p.onUsb        = true;
    f.probes.probes.push_back(p);
    return f;
}

void settingsRows() {
    LogColumns columns;
    columns.module               = true;
    columns.text.typenameMarkers = true;
    auto const b                 = settingsForm(facts(), columns);
    CHECK(has(b, "✔ host time") && has(b, "✔ module") && has(b, "✘ function"),
          "the columns as switches");
    CHECK(has(b, "✘ metric markers") && has(b, "✔ typenames"), "the message's markers as switches");
    auto const typenames = actionOf(b, "typenames");
    CHECK(typenames && std::get_if<action::Run>(&*typenames) != nullptr
            && std::get<action::Run>(*typenames).command == Command::toggleTypenames,
          "a marker's switch runs its command");
    CHECK(has(b, "cannot write /logs/a.rttlog") && has(b, "◉ unix sockets")
            && has(b, "exposed: a duplex port"),
          "the log file's error, the transport, a bind address that is not loopback");
    CHECK(has(b, "/run/a/control.sock · 1 client") && has(b, "shell") && has(b, "2.0KB dropped"),
          "the control socket, the duplex channel");
    auto const column = actionOf(b, "function");
    CHECK(column && std::get_if<action::Run>(&*column) != nullptr
            && std::get<action::Run>(*column).command == Command::toggleFunction,
          "a column's switch runs its command");
    auto const tcp = actionOf(b, "TCP ports");
    CHECK(tcp && std::get_if<action::Transport>(&*tcp) != nullptr
            && !std::get<action::Transport>(*tcp).unixSockets,
          "TCP ports: the transport");
    auto const port = actionOf(b, "Port …");
    CHECK(port && std::get_if<action::Edit>(&*port) != nullptr
            && std::get<action::Edit>(*port).field == Field::controlPort,
          "Port …: a value for the prompt");
}

ProbePick pick(Backend     backend,
               ConnectBy   by,
               std::string name = {}) {
    return {.backend = backend, .by = by, .name = std::move(name)};
}

TargetPort::Probe kvasirFound() {
    return {.serialNumber = 0x5100'0001,
            .product      = "Kvasir probe at 192.0.2.21",
            .nickName     = "bench",
            .onUsb        = false,
            .kvasir       = true};
}

TargetPort::Probe kvasirPlugged() {
    return {.serialNumber = 0x0BAD'F00D,
            .product      = "Kvasir probe",
            .nickName     = "1-4",
            .onUsb        = true,
            .kvasir       = true};
}

// the probe a button of that text picks
std::optional<ProbePick> pickedBy(Page const&      page,
                                  std::string_view text) {
    auto const        a    = actionOf(page, text);
    auto const* const pick = a ? std::get_if<action::PickProbe>(&*a) : nullptr;
    return pick != nullptr ? std::optional{pick->probe} : std::nullopt;
}

// the connection lists the probes of both kinds, whichever is chosen or in use
void debuggerRows() {
    auto f = facts();
    f.probes.probes.push_back(kvasirFound());
    f.probes.probes.push_back(kvasirPlugged());
    f.probes.notes.emplace_back("Kvasir probes on USB could not be looked for: no USB");
    DebuggerChoice c;
    c.probe.name = "left";
    auto b       = debuggerForm(f, c);
    CHECK(has(b, "○ not running") && has(b, "▶ running"), "the link, the core");
    CHECK(has(b, "◉ J-Link 123 \"left\" · on USB") && has(b, "→ the J-Link \"left\""),
          "the probe chosen by its nickname");
    CHECK(has(b, "○ Kvasir probe at 192.0.2.21 51000001 \"bench\" · on the network")
            && has(b, "○ Kvasir probe 0BADF00D \"1-4\" · on USB"),
          "the Kvasir probes beside the J-Links");
    CHECK(has(b, "○ the only J-Link on USB") && has(b, "○ the only Kvasir probe on USB")
            && has(b, "○ the only Kvasir probe that answers a search"),
          "and the only one of each way");
    CHECK(has(b, "⚠ Kvasir probes on USB could not be looked for: no USB"),
          "what could not be looked for");
    CHECK(pickedBy(b, "J-Link 123") == pick(Backend::jlink, ConnectBy::usb, "123"),
          "a J-Link picked by its serial number");
    CHECK(pickedBy(b, "Kvasir probe at 192.0.2.21")
            == pick(Backend::probe, ConnectBy::search, "51000001"),
          "a row sets the kind and the way: one on the network by a search");
    CHECK(pickedBy(b, "Kvasir probe 0BADF00D") == pick(Backend::probe, ConnectBy::usb, "0BADF00D"),
          "one on USB there");
    CHECK(pickedBy(b, "the only Kvasir probe on USB") == pick(Backend::probe, ConnectBy::usb),
          "the only one by no name");
    auto const halt = actionOf(b, "Halt");
    CHECK(halt && std::get_if<action::Core>(&*halt) != nullptr
            && std::holds_alternative<target_op::Halt>(std::get<action::Core>(*halt).op),
          "halt: a core op");

    c.probe = pick(Backend::probe, ConnectBy::search, "bench");
    b       = debuggerForm(f, c);
    CHECK(has(b, "→ the Kvasir probe \"bench\" a search finds")
            && has(b, "◉ Kvasir probe at 192.0.2.21") && has(b, "○ Kvasir probe 0BADF00D")
            && has(b, "○ J-Link 123"),
          "a Kvasir probe chosen: the J-Links stay in the list");
    c.probe = pick(Backend::probe, ConnectBy::usb, "0badf00d");
    b       = debuggerForm(f, c);
    CHECK(has(b, "→ the Kvasir probe 0BADF00D on USB") && has(b, "◉ Kvasir probe 0BADF00D")
            && has(b, "○ Kvasir probe at 192.0.2.21"),
          "one on USB, by its serial number");

    f.halted = true;
    c.probe  = pick(Backend::jlink, ConnectBy::address);
    c.host   = "192.0.2.7";
    b        = debuggerForm(f, c);
    CHECK(has(b, "⏸ halted") && has(b, "→ the J-Link at 192.0.2.7")
            && has(b, "at an address:◉ J-Link") && has(b, "○ Kvasir probe")
            && !has(b, "◉ J-Link 123"),
          "halted; at an address: whose, and none of the list");
    auto const at = actionOf(b, "○ Kvasir probe");
    CHECK(at.has_value(), "the other kind to choose");
    c.probe.backend = Backend::probe;
    CHECK(has(debuggerForm(f, c), "→ the Kvasir probe at 192.0.2.7"), "a Kvasir probe there");
}

// a kind the printer cannot use is listed all the same, with the reason instead of a choice
void refusedKindRows() {
    auto f = facts();
    f.probes.probes.push_back(kvasirPlugged());
    f.kvasirRefused = "a Kvasir probe reaches an RP2350 only, not ANOTHER";
    auto const b    = debuggerForm(f, {});
    CHECK(has(b, "Kvasir probe 0BADF00D \"1-4\" · on USB") && !has(b, "○ Kvasir probe"),
          "listed, and nothing to choose");
    CHECK(has(b, "not to choose here: a Kvasir probe reaches an RP2350 only, not ANOTHER"), "why");
    CHECK(!pickedBy(b, "Kvasir probe") && !has(b, "the only Kvasir probe"), "no button for one");
    CHECK(pickedBy(b, "J-Link 123").has_value(), "the J-Links as ever");
}

// the Link box says which probe the printer is on, as far as the transport told it
void probeInUseRow() {
    auto           f = facts();
    DebuggerChoice c;
    CHECK(!has(debuggerForm(f, c), "SWCLK") && !has(debuggerForm(f, c), "last connection"),
          "before the first connection: nothing said of a probe");
    f.probe = ProbeInUse{.backend = Backend::probe,
                         .serial  = 0x0BAD'F00D,
                         .way     = ProbeWay::usb,
                         .build   = "2.1.0-0a1b2c3d",
                         .swclk   = Kilohertz{25'000}};
    CHECK(has(debuggerForm(f, c),
              "last connection: Kvasir probe 0BADF00D on USB · build 2.1.0-0a1b2c3d · SWCLK 25000 "
              "kHz"),
          "a Kvasir probe on USB, whatever the page has chosen since: its serial number, its "
          "firmware, its clock");
    f.probe->way = ProbeWay::network;
    f.probe->swclk.reset();
    CHECK(has(debuggerForm(f, c), "Kvasir probe 0BADF00D on the network · build 2.1.0-0a1b2c3d")
            && !has(debuggerForm(f, c), "SWCLK"),
          "on the network; a clock nobody told is left out");
    f.probe = ProbeInUse{.serial = 123};
    CHECK(has(debuggerForm(f, c), "last connection: J-Link 123")
            && !has(debuggerForm(f, c), "build")
            && !has(debuggerForm(f, c), "last connection: J-Link 123 on"),
          "a J-Link: its serial number, and nothing it does not tell");
}

void statisticsRows() {
    PrinterFacts f;
    f.statistics.sessionStartTime   = std::chrono::system_clock::time_point{};
    f.statistics.totalBuildsStarted = 4;
    f.statistics.successfulBuilds   = 3;
    f.statistics.failedBuilds       = 1;
    EntryStore::Mirror mirror;
    auto const         b
      = statisticsForm(f,
                       mirror,
                       std::chrono::system_clock::time_point{} + std::chrono::seconds{3725});
    CHECK(has(b, "up 1h 02m 05s") && has(b, "builds: 4 started · 3 ok · 1 failed · 75.0 % ok"),
          "the uptime, the builds");
    auto const reset = actionOf(b, "Reset the statistics");
    CHECK(reset && std::holds_alternative<action::ResetStatistics>(*reset), "its reset");
}

void appendKeepsActions() {
    Page a;
    a.box("one").push_back({a.button("one", WindowAction{action::ListProbes{}})});
    Page b;
    b.box("two").push_back(
      {b.button("two", WindowAction{action::ResetProbe{}}, ButtonLook::danger)});
    b.tool("tool", WindowAction{action::ReadRecords{}});
    a.append(std::move(b));
    CHECK(a.boxes.size() == 2 && a.actions.size() == 3 && a.boxes[1].rows[0][0].action == 2
            && std::holds_alternative<action::ResetProbe>(a.actions[1]),
          "the appended box's button still resets the probe");
    CHECK(a.tools.size() == 1 && a.tools[0].action == 3
            && std::holds_alternative<action::ReadRecords>(a.actions[2]),
          "and its tool still reads the records");
    auto const detail = a.boxes[1].rows[0][0].detail;
    CHECK(buttonLook(detail) == ButtonLook::danger && !buttonOn(detail)
            && buttonTone(detail) == Tone::plain,
          "a button keeps its look");
}

void gaugeValueName() {
    CHECK_EQ(gaugeText(0.5, 4), std::string{"██░░"}, "half of four cells");
    CHECK_EQ(gaugeText(1.0 / 16.0, 2), std::string{"▏░"}, "an eighth of a cell");
    CHECK_EQ(watchValue({std::byte{0xff}}),
             std::string{"255 / -1 / 0xff"},
             "a byte: unsigned, signed, hex");
    CHECK_EQ(watchValue({std::byte{0}, std::byte{0}, std::byte{0x80}, std::byte{0x3f}}),
             std::string{"1065353216 / 1065353216 / 0x3f800000 / 1f"},
             "four bytes: also as a float");
    std::string const deep = "ns::Ring<" + std::string(200, 'x') + "<int>>::buffer";
    auto const        cut  = shortName(deep);
    CHECK(cut.size() < deep.size() && cut.contains("…"), "a long nested name is cut");
}

void healthRows() {
    Inspection s;
    s.symbolCount = 10;
    s.lldMap      = true;
    s.haveUbsan   = true;
    s.ubsan       = records::Ubsan{.count = 2, .lastReturnAddress = 0x1000'0100};
    s.ubsanWhere  = "f()";
    s.havePanic   = true;
    Inspection::Stack st;
    st.name = "main";
    st.low  = 0x2000'0000;
    st.high = 0x2000'1000;
    st.use  = records::StackUse{.size = 4096, .used = 3900, .never = 196};
    s.stacks.push_back(st);
    HealthChoice c;
    auto         b = healthForm(s, false, c);
    CHECK(has(b, "symbols from the linker map: 10 (lld)") && has(b, "2 since boot")
            && has(b, "0x10000100  f()"),
          "the map, the sanitizer count and where");
    CHECK(has(b, "not in this image (no Fault::HandlerFor)") && has(b, "empty: no panic")
            && has(b, "95.2 %  3900 of 4096 B used"),
          "no fault record, an empty panic record, a stack nearly full");
    auto const read = actionOf(b, "Read now");
    CHECK(read && std::holds_alternative<action::ReadRecords>(*read) && !b.tools.empty(),
          "read now: a tool of the page");
    auto const arm = actionOf(b, "Raise a panic");
    CHECK(arm && std::holds_alternative<action::ArmPanic>(*arm), "the first click arms");
    c.panicCause     = 1;
    c.panicArmed     = true;
    b                = healthForm(s, true, c);
    auto const raise = actionOf(b, "Raise it now");
    CHECK(raise && std::get_if<action::RaisePanic>(&*raise) != nullptr
            && std::get<action::RaisePanic>(*raise).cause == 1 && has(b, "◉ abort")
            && has(b, "to leave it"),
          "armed: the second raises the chosen cause; halted: the way out");
}

void traceRows() {
    Inspection       s;
    Inspection::Ring r;
    r.name     = "events";
    r.fields   = {"t", "v"};
    r.count    = 3;
    r.capacity = 8;
    r.rows     = {
      {.index = 1,   .values = {100, 7}},
      {.index = 2,   .values = {130, 8}},
      {.index = 3, .values = {175, 255}}
    };
    s.rings.push_back(r);
    TraceChoice c;
    c.delta = true;
    c.hex   = true;
    c.rows  = 2;
    auto b  = traceForm(s, c);
    CHECK(has(b, "events: 3 written, capacity 8, the last 2") && has(b, "Δ t"),
          "the ring, its delta column");
    CHECK(has(b, "0x82") && has(b, "+30") && has(b, "0xff") && has(b, "+45"),
          "hex values, each delta from the row before (the first shown has one too)");
}

void watchRows() {
    Inspection        s;
    Inspection::Watch w;
    w.name       = "counter";
    w.address    = 0x2000'0010;
    w.size       = 4;
    w.symbolSize = 4;
    w.value      = {std::byte{5}, std::byte{0}, std::byte{0}, std::byte{0}};
    w.changes    = 3;
    w.changed    = Clock::time_point{} + std::chrono::seconds{10};
    s.watches.push_back(w);
    auto const b   = watchForm(s, Clock::time_point{} + std::chrono::seconds{10});
    auto const add = actionOf(b, "Watch …");
    CHECK(add && std::get_if<action::Edit>(&*add) != nullptr
            && std::get<action::Edit>(*add).field == Field::watch,
          "➕ Watch … asks for a symbol (its matches: the dialog's)");
    auto const drop = actionOf(b, "✖");
    CHECK(drop && std::get_if<action::Unwatch>(&*drop) != nullptr
            && std::get<action::Unwatch>(*drop).name == "counter",
          "✖ un-watches it");
    CHECK(has(b, "5 / 5 / 0x00000005") && has(b, "3 change(s)"),
          "the watch: its value, its changes");
}

}   // namespace

int main(int    argc,
         char** argv) {
    return uc_log::test::run(argc,
                             argv,
                             {
                               {      "settingsRows",       settingsRows},
                               {      "debuggerRows",       debuggerRows},
                               {   "refusedKindRows",    refusedKindRows},
                               {     "probeInUseRow",      probeInUseRow},
                               {    "statisticsRows",     statisticsRows},
                               {"appendKeepsActions", appendKeepsActions},
                               {    "gaugeValueName",     gaugeValueName},
                               {        "healthRows",         healthRows},
                               {         "traceRows",          traceRows},
                               {         "watchRows",          watchRows},
    });
}
