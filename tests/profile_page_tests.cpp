// The window's profile page without a window (ProfileRank.hpp, ProfilePage.hpp, Profile.hpp's ProfileFollow, the
// profile's questions in Questions.hpp): a profile ranked by the map's functions for each core and for all together,
// shares that add up, kvasir_bench.py profile's totals line, an empty profile, one of samples without an address, the
// bound's `uncounted`, the page's states and buttons, a long name, the follow of a running profile. No window, no
// clock: the times are given.
#include "uc_log/printer/Profile.hpp"

#include "support/Check.hpp"
#include "uc_log/detail/Lifetimebound.hpp"
#include "uc_log/printer/InspectorText.hpp"
#include "uc_log/printer/MapSymbols.hpp"
#include "uc_log/printer/ProfilePage.hpp"
#include "uc_log/printer/ProfileRank.hpp"
#include "uc_log/printer/Questions.hpp"
#include "uc_log/printer/TargetInspector.hpp"
#include "uc_log/printer/WindowActions.hpp"

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

using namespace uc_log::printer;

namespace {

// three functions as lld writes them (a Thumb function's address has bit 0 set), data after them
constexpr char const* mapText
  = "     VMA      LMA     Size Align Out     In      Symbol\n"
    "10000000 10000000     1000     4 .text\n"
    "10000100 10000100      100     4         a.o:(.text.loop)\n"
    "10000101 10000101      100     1                 loop()\n"
    "10000200 10000200      100     4         a.o:(.text.isr)\n"
    "10000201 10000201      100     1                 isr()\n"
    "10000300 10000300       40     4         a.o:(.text.idle)\n"
    "10000301 10000301       40     1                 idle()\n"
    "20000000 20000000      100     4 .bss\n"
    "20000000 20000000        4     4                 counter\n";

MapSymbols symbols() {
    std::istringstream in{mapText};
    return MapSymbols::parse(in);
}

ProfileCore core(std::uint8_t                                 number,
                 std::vector<std::pair<std::uint32_t,
                                       std::uint64_t>> const& counts,
                 std::uint64_t                                none = 0) {
    ProfileCore c{.core = number, .none = none};
    for(auto const& [pc, n] : counts) { c.count(pc, n); }
    c.samples = c.none + c.counted();
    return c;
}

Profile ended(std::vector<ProfileCore>  cores,
              std::chrono::microseconds lasted = std::chrono::milliseconds{20}) {
    return Profile{.state    = Profile::State::ended,
                   .byItself = true,
                   .lasted   = lasted,
                   .cores    = std::move(cores)};
}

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

// the box whose legend holds `text`
PageBox const* boxOf(Page const& p    UC_LOG_LIFETIMEBOUND,
                     std::string_view text) {
    for(auto const& box : p.boxes) {
        if(box.legend.contains(text)) { return &box; }
    }
    return nullptr;
}

// an inspector snapshot whose last profile is `profile`, ranked by the map
TargetInspector::Snapshot withResult(Profile const&          profile,
                                     target_op::ProfileStart asked
                                     = {.cores    = 0,
                                        .duration = profileTimeFirst}) {
    TargetInspector::Snapshot s;
    s.profile.result        = rankProfile(profile, symbols());
    s.profile.resultRequest = asked;
    return s;
}

void rankByFunction() {
    // loop() twice (one address with the Thumb bit), isr() once, an address in no function, data
    auto const r = rankProfile(ended({
                                 core(0,
                                      {{0x10000101U, 300},
                                          {0x10000180U, 200},
                                          {0x10000210U, 300},
                                          {0x10000F00U, 50},
                                          {0x20000000U, 10}},
                                      40)
    }),
                               symbols());
    CHECK(r.views.size() == 1 && r.views[0].core == 0 && r.lasted == std::chrono::milliseconds{20}
            && r.byItself,
          "one core: one view, its time and how it was sampled");
    auto const& v = r.views[0];
    CHECK(
      v.samples == 900 && v.none == 40 && v.counted == 860 && v.outside == 60,
      "the totals: every sample, those without an address, those counted, those in no function");
    CHECK(v.functions.size() == 3 && v.functions[0].name == "loop()"
            && v.functions[0].samples == 500 && v.functions[0].address == 0x10000100U
            && v.functions[1].name == "isr()" && v.functions[1].samples == 300,
          "by function, the most sampled first; an address with the Thumb bit is the function's");
    CHECK(v.functions[2].name.empty() && v.functions[2].samples == 60,
          "the samples in no function (code or data) as one row of their own");
    CHECK(!v.onlyZero, "addresses other than 0");

    // equal samples: by the function's address, not by the order the counts came in
    auto const tie = rankProfile(ended({
                                   core(0, {{0x10000300U, 5}, {0x10000200U, 5}}
                                    )
    }),
                                 symbols());
    CHECK(tie.views[0].functions[0].name == "isr()" && tie.views[0].functions[1].name == "idle()",
          "a tie keeps the functions' address order");

    auto const zero = rankProfile(ended({
                                    core(0, {{0U, 7}}
                                     )
    }),
                                  symbols());
    CHECK(zero.views[0].onlyZero && zero.views[0].outside == 7,
          "every counted sample at 0: the core has no DWT_PCSR");
}

void twoCores() {
    auto const r = rankProfile(ended({
                                 core(0, {{0x10000110U, 10}, {0x10000210U, 30}},
                                  5),
                                 core(1, {{0x10000110U, 40}},
                                  1)
    }),
                               symbols());
    CHECK(r.views.size() == 3 && !r.views[0].core && r.views[1].core == 0 && r.views[2].core == 1,
          "two cores: all of them together first, then each, lowest first");
    CHECK(r.views[0].samples == 86 && r.views[0].none == 6 && r.views[0].counted == 80
            && r.views[0].functions[0].name == "loop()" && r.views[0].functions[0].samples == 50,
          "together: the totals and the counts of both");
    CHECK(r.views[1].functions[0].name == "isr()" && r.views[2].functions.size() == 1,
          "each core ranked on its own");
    TargetInspector::Snapshot s   = withResult(ended({
      core(0, {{0x10000110U, 10}}
       ),
      core(1, { {0x10000210U, 4}}
       )
    }));
    auto const                all = profileForm(s, {}, {}, {});
    CHECK(has(all, "◉ all cores") && has(all, "○ core 0") && has(all, "○ core 1")
            && boxOf(all, "📊 all cores") != nullptr,
          "the page offers each view, the first chosen");
    auto const pick = actionOf(all, "○ core 1");
    CHECK(pick && std::holds_alternative<action::ProfileView>(*pick)
            && std::get<action::ProfileView>(*pick).view == 2,
          "a click picks the view by its place");
    auto const one = profileForm(s, {.view = 2}, {}, {});
    CHECK(has(one, "◉ core 1") && has(one, "4 samples over") && !has(one, "loop()"),
          "core 1 alone: its totals and its functions");
    auto const past = profileForm(s, {.view = 7}, {}, {});
    CHECK(has(past, "◉ core 1"), "a view past the last: the last");
}

void sharesAddUp() {
    auto const r = rankProfile(
      ended({
        core(0, {{0x10000110U, 1}, {0x10000210U, 1}, {0x10000310U, 1}, {0x10000F00U, 4}},
         3)
    }),
      symbols());
    auto const rows = profileRows(r.views[0]);
    double     sum{};
    for(auto const& row : rows) { sum += row.share; }
    CHECK(
      rows.size() == 4 && std::abs(sum - 1.0) < 1e-12 && rows.back().cumulative == 1.0,
      "the shares of every row add up to all ranked samples; the last cumulative is all of them");
    CHECK(rows[0].name.empty() && std::abs(rows[0].share - 4.0 / 7.0) < 1e-12
            && std::abs(rows[1].cumulative - 5.0 / 7.0) < 1e-12,
          "a share is of the counted samples, not of those without an address");
    auto const p = profileForm(
      withResult(ended({
        core(0, {{0x10000110U, 1}, {0x10000210U, 1}, {0x10000310U, 1}, {0x10000F00U, 4}},
         3)
    })),
      {},
      {},
      {});
    auto const* table = boxOf(p, "🔥 4 functions");
    CHECK(table != nullptr && table->rows.size() == 5 && rowText(table->rows[0]).contains("cum.")
            && rowText(table->rows[1]).contains("57.1 %")
            && rowText(table->rows[1]).contains("?? in no function of the map")
            && rowText(table->rows[4]).contains("100.0 %"),
          "the table: its heading, then samples, share and the shares down to the row");
}

void totalsAsTheCommandLine() {
    // tools/test_kvasir_bench.py test_one_answer and test_what_is_not_ranked_is_said: the same numbers, the same
    // words - but where the functions come from (the map here, the ELF there), and no clause for addresses an answer
    // left out (the page has every count)
    auto const r = rankProfile(
      ended({
        core(0,
             {{0x10000110U, 300}, {0x10000210U, 500}, {0x10000310U, 100}, {0x10000120U, 100}},
             100)
    }),
      symbols());
    CHECK(profileTotals(r.views[0], r.lasted)
            == "1000 samples over 0.02 s (50,000/s), 100 without a PC (0xFFFFFFFF)",
          profileTotals(r.views[0], r.lasted).c_str());
    ProfileView v{.core      = 0,
                  .samples   = 14,
                  .none      = 3,
                  .uncounted = 2,
                  .counted   = 8,
                  .failed    = 1,
                  .outside   = 4,
                  .onlyZero  = false,
                  .functions = {}};
    CHECK(profileTotals(v, std::chrono::microseconds{0})
            == "8 samples over 0 s, 3 without a PC (0xFFFFFFFF), 2 the probe or the printer had no "
               "room to count, 1 reads the target did not answer, 4 outside the map's functions",
          profileTotals(v, std::chrono::microseconds{0}).c_str());
    // a cancelled profile lasts to the microsecond: six digits, as Python's `:g` writes 1.31008 and 10.0001
    CHECK(profileTotals(v, std::chrono::microseconds{1'310'080})
              .starts_with("8 samples over 1.31008 s (6/s)")
            && profileTotals(v, std::chrono::microseconds{10'000'100})
                 .starts_with("8 samples over 10.0001 s (1/s)"),
          profileTotals(v, std::chrono::microseconds{1'310'080}).c_str());
    CHECK(sampleRate(1000, std::chrono::milliseconds{20}).numerical_value_in(mp_units::si::hertz)
            == 50'000.0,
          "the rate: a quantity in samples a second");
    CHECK(groupedNumber(0) == "0" && groupedNumber(999) == "999" && groupedNumber(1000) == "1,000"
            && groupedNumber(1234567) == "1,234,567",
          "thousands set apart");
}

void emptyProfiles() {
    auto const none = profileForm(withResult(ended({})), {}, {}, {});
    CHECK(has(none, "no core in the profile") && boxOf(none, "🔥") == nullptr,
          "a profile of no core: said, no table");
    auto const quiet = profileForm(withResult(ended({core(0, {})})), {}, {}, {});
    CHECK(has(quiet, "0 samples over 0.02 s (0/s)") && has(quiet, "no samples")
            && boxOf(quiet, "🔥") == nullptr,
          "a core with no samples: its totals and why there is no table");
    auto const idle = profileForm(TargetInspector::Snapshot{}, {}, {}, {});
    CHECK(has(idle, "no profile yet") && actionOf(idle, "🗑 Clear") == std::nullopt,
          "nothing sampled yet: how to get it, nothing to clear");
}

void onlyWithoutAnAddress() {
    auto const p = profileForm(withResult(ended({core(0, {}, 50)})), {}, {}, {});
    CHECK(has(p, "0 samples over 0.02 s (0/s), 50 without a PC (0xFFFFFFFF)")
            && has(p, "every sample read 0xFFFFFFFF: the core is halted")
            && boxOf(p, "🔥") == nullptr,
          "every sample without an address: the totals say so, and why");
}

void uncountedShown() {
    // more addresses than a core's counts hold: one beyond them is uncounted, one already there still counts
    ProfileCore c{.core = 0};
    for(std::uint32_t i = 0; i != profileAddressesMost; ++i) {
        c.counts.emplace_hint(c.counts.end(), 2 * i, 1);
    }
    c.count(2 * static_cast<std::uint32_t>(profileAddressesMost), 3);
    c.count(4, 2);
    c.samples = c.counted() + c.uncounted;
    CHECK(c.uncounted == 3 && c.counts.at(4) == 3,
          "past the bound: uncounted; one already counted still counts");
    auto const p = profileForm(withResult(ended({std::move(c)})), {}, {}, {});
    CHECK(has(p, "3 the probe or the printer had no room to count"),
          "the bound's uncounted in the totals line");
}

void pageStates() {
    TargetInspector::Snapshot s;
    auto const                now = Clock::time_point{} + std::chrono::hours{1};
    ProfileChoice const       choice{
      .request = {.cores = 3, .duration = std::chrono::seconds{5}}
    };
    auto const idle  = profileForm(s, choice, now, {});
    auto const start = actionOf(idle, "▶ Start");
    CHECK(start && std::holds_alternative<action::StartProfile>(*start)
            && std::get<action::StartProfile>(*start).request.cores == 3
            && std::get<action::StartProfile>(*start).request.duration == std::chrono::seconds{5},
          "Start asks for what the page chose");
    auto const time  = actionOf(idle, "✎ 5 s …");
    auto const cores = actionOf(idle, "✎ cores 0 and 1 …");
    CHECK(time && std::get<action::Edit>(*time).field == Field::profileDuration && cores
            && std::get<action::Edit>(*cores).field == Field::profileCores,
          "the time and the cores: each asked in the dialog");

    s.profile.running  = true;
    s.profile.request  = choice.request;
    s.profile.started  = now - std::chrono::seconds{2};
    auto const running = profileForm(s, choice, now, {});
    auto const cancel  = actionOf(running, "■ Cancel");
    CHECK(cancel && std::holds_alternative<action::StopProfile>(*cancel)
            && !actionOf(running, "▶ Start") && !actionOf(running, "🗑 Clear"),
          "while it runs: Cancel, no second start, nothing to clear");
    CHECK(has(running, "● sampling cores 0 and 1 for 5 s:") && has(running, "████████░")
            && has(running, " 2.0 of 5 s"),
          "its progress from its start: 2 of 5 s, the bar two fifths full");
    s.profile.byItself = true;
    s.profile.started  = now - std::chrono::seconds{9};
    CHECK(has(profileForm(s, choice, now, {}), "● 5 s sampled: its end comes")
            && has(profileForm(s, choice, now, {}), " 5.0 of 5 s · by the probe itself"),
          "past its time: waiting for its end, never more than its time");
    s.profile.stopping = true;
    CHECK(has(profileForm(s, choice, now, {}), "● stopping"), "a stop sent: said");

    s.profile         = {};
    s.profile.error   = "not started: a profile runs already";
    auto const failed = profileForm(s, choice, now, {});
    CHECK(has(failed, "✘ not started: a profile runs already") && actionOf(failed, "▶ Start")
            && actionOf(failed, "🗑 Clear"),
          "a failed start: why, said in the page; start again, or clear it");
    auto const* why = boxOf(failed, "⏱ Profile");
    CHECK(why != nullptr && why->rows.size() == 2 && why->rows[1].size() == 7
            && why->rows[1][2].text == "started: ",
          "the why word by word: a narrow window wraps it, never cuts it off");
    CHECK(profileTime(std::chrono::microseconds{1'310'080}) == "1.31008 s"
            && profileTime(std::chrono::minutes{10}) == "600 s"
            && profileTime(std::chrono::milliseconds{1}) == "0.001 s"
            && profileTime(std::chrono::milliseconds{250}) == "0.25 s",
          "times as Python's `:g`: six digits, no trailing zeros");

    auto ended5               = withResult(ended(
                                             {
                                               core(0, {{0x10000110U, 4}}
                                                )
    },
                                             std::chrono::milliseconds{1500}),
                                           choice.request);
    ended5.profile.endedEarly = true;
    CHECK(has(profileForm(ended5, choice, now, {}),
              "○ ended: cores 0 and 1, 5 s asked, stopped after 1.5 s"),
          "cancelled: what was asked for and when it stopped");
}

void longAndNarrow() {
    std::string const name
      = "Kvasir::I2C::Queued<Kvasir::I2C::Hw<Kvasir::Peripheral::I2C0, Kvasir::Io::Pin<0, 20>, "
        "Kvasir::Io::Pin<0, 21>, std::integral_constant<unsigned, 400000u>>, "
        "Kvasir::Atomic::Queue<Kvasir::I2C::Request<Kvasir::I2C::Address<0x48>, 16u>, 32u>, "
        "Kvasir::Fifo<std::array<std::uint8_t, 64u>>>::onInterruptOfTheBusThatNamesItself()";
    std::string const map = std::string{"     VMA      LMA     Size Align Out     In      Symbol\n"
                                        "10000000 10000000     1000     4 .text\n"
                                        "10000100 10000100      100     4         a.o:(.text.f)\n"
                                        "10000101 10000101      100     1                 "}
                          + name + "\n";
    std::istringstream        in{map};
    auto const                table = MapSymbols::parse(in);
    TargetInspector::Snapshot s;
    s.profile.result = rankProfile(ended({
                                     core(0, {{0x10000110U, 9}}
                                      )
    }),
                                   table);
    auto const  p    = profileForm(s, {}, {}, {.rows = 5, .nameCells = 60});
    auto const* box  = boxOf(p, "🔥 1 function");
    auto const  row
      = box != nullptr && box->rows.size() == 2 ? rowText(box->rows[1]) : std::string{};
    CHECK(row.contains("…") && row.contains("onInterruptOfTheBusThatNamesItself()")
            && row.size() < name.size(),
          "a long name shortened as the other pages do, its end kept");
    // shortName's "<…>" is 5 bytes in 3 cells: a name it brings within the cells is kept whole, its front with it
    std::string const templated
      = "Kvasir::Bus<Kvasir::Pin<Kvasir::Port0, 17u>, Kvasir::Pin<Kvasir::Port0, 18u>>::run()";
    auto const folded = shortName(templated, 60);
    auto const cells  = Detail::profileCells(folded);
    CHECK(folded.size() > cells && cells <= 60 && Detail::profileName(templated, cells) == folded
            && Detail::profileName(templated, cells).starts_with("Kvasir::Bus<"),
          Detail::profileName(templated, cells).c_str());
    CHECK(Detail::profileName(templated, cells - 1) == "…" + folded.substr(2)
            && Detail::profileCells(Detail::profileName(templated, 10)) == 10,
          "one cell fewer: the end kept behind a \"…\", the cells counted, not the bytes");
    // more functions than rows: a part of them, a scrollbar beside, the first row shown where asked
    auto const  many = withResult(ended({
      core(0, {{0x10000110U, 9}, {0x10000210U, 8}, {0x10000310U, 7}, {0x10000F00U, 6}}
       )
    }));
    auto const  part = profileForm(many, {.top = 2}, {}, {.rows = 2, .nameCells = 10});
    auto const* rows = boxOf(part, "🔥 4 functions · rows 3-4 of 4");
    CHECK(rows != nullptr && rows->scroll && rows->scroll->skip == 1 && rows->scroll->first == 2
            && rows->scroll->total == 4 && rows->rows.size() == 3
            && rowText(rows->rows[1]).contains("idle()"),
          "two rows of four from the third: the legend says which, the heading stays");
    auto const end = profileForm(many, {.top = 9}, {}, {.rows = 3, .nameCells = 10});
    CHECK(boxOf(end, "rows 2-4 of 4") != nullptr, "a first row past the end: the last rows");
}

void questions() {
    CHECK(profileCoresOf("") == std::uint8_t{0} && profileCoresOf("  ") == std::uint8_t{0}
            && profileCoresOf("1") == std::uint8_t{2} && profileCoresOf("0 1") == std::uint8_t{3}
            && profileCoresOf("0,7") == std::uint8_t{0x81}
            && profileCoresOf("1 1") == std::uint8_t{2},
          "core numbers, separated by spaces or commas; none: the attached core");
    CHECK(!profileCoresOf("8") && !profileCoresOf("-1") && !profileCoresOf("a")
            && !profileCoresOf("1x"),
          "no core 8, nothing that is no number");
    CHECK(profileCoresValue(0).empty() && profileCoresValue(3) == "0 1"
            && profileCoresValue(0x81) == "0 7",
          "a mask as the field's text");
    CHECK(profileCores(0) == "the attached core" && profileCores(2) == "core 1"
            && profileCores(3) == "cores 0 and 1" && profileCores(0x0B) == "cores 0, 1 and 3",
          "a mask in words");
    auto const choices = profileCoreChoices("0 1");
    CHECK(choices.size() == 4 && choices[0].value.empty() && choices[3].value == "0 1"
            && choices[3].on && !choices[0].on,
          "the choices: the attached core, each core, both; the one now ticked");
    CHECK(questionOf(Field::profileDuration, 0, "J-Link").title.contains("How long")
            && questionOf(Field::profileCores, 0, "Kvasir probe")
                 .about.contains("empty: the core the printer is attached"),
          "each question says what it asks and what empty means");
}

void follow() {
    using std::chrono::milliseconds;
    using Step = ProfileFollow::Step;
    ProfileFollow f{milliseconds{100}};
    CHECK(f.running(milliseconds{50}, false) == Step::poll
            && f.running(milliseconds{100} + profileEndGrace, false) == Step::poll && !f.stopped(),
          "within its time and the grace behind it: looked at again");
    CHECK(f.running(milliseconds{101} + profileEndGrace, false) == Step::stop && f.stopped(),
          "past both: stopped, once");
    CHECK(f.running(milliseconds{101} + 2 * profileEndGrace, false) == Step::poll
            && f.running(milliseconds{102} + 2 * profileEndGrace, false) == Step::givenUp,
          "not ended the grace after its stop: given up");
    ProfileFollow asked{milliseconds{100}};
    CHECK(asked.running(milliseconds{1}, true) == Step::stop
            && asked.running(milliseconds{2}, true) == Step::poll,
          "a stop asked for: sent once, then looked at");

    std::vector<std::vector<std::byte>> const none{profileBytes(Profile{})};
    std::vector<std::vector<std::byte>> const bad{{std::byte{9}}};
    std::vector<std::vector<std::byte>> const running{
      profileBytes(Profile{.state = Profile::State::running, .byItself = true})};
    CHECK(!polledProfile(none) && polledProfile(none).error().contains("ended with the connection"),
          "no profile there any more: it ended with its connection");
    CHECK(!polledProfile(bad) && !polledProfile({})
            && polledProfile(bad).error().contains("no profile"),
          "bytes that are no profile's");
    CHECK(polledProfile(running) && polledProfile(running)->byItself, "a running one");
}

}   // namespace

int main(int    argc,
         char** argv) {
    return uc_log::test::run(argc,
                             argv,
                             {
                               {        "rankByFunction",         rankByFunction},
                               {              "twoCores",               twoCores},
                               {           "sharesAddUp",            sharesAddUp},
                               {"totalsAsTheCommandLine", totalsAsTheCommandLine},
                               {         "emptyProfiles",          emptyProfiles},
                               {  "onlyWithoutAnAddress",   onlyWithoutAnAddress},
                               {        "uncountedShown",         uncountedShown},
                               {            "pageStates",             pageStates},
                               {         "longAndNarrow",          longAndNarrow},
                               {             "questions",              questions},
                               {                "follow",                 follow},
    });
}
