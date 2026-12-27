// uc_log/probe/StatusText.hpp: what a Kvasir debug probe says of itself in words - why its run began, how it does, a
// stretch in which it could not read the target - and what of it a printer says, and how often (SelfNews).
#include "support/Check.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/probe/HostWire.hpp"
#include "uc_log/probe/StatusText.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <tuple>
#include <vector>

namespace {

using namespace uc_log::probe;
using namespace std::chrono_literals;
using W = HostWire;

void times() {
    CHECK(readable(0us) == "0 ms" && readable(820'900us) == "820 ms", "below a second: ms");
    CHECK(readable(3'290ms) == "3.2 s" && readable(119'999ms) == "119.9 s", "below two minutes: s");
    CHECK(readable(2min) == "2 min 0 s" && readable(119min + 59s) == "119 min 59 s", "minutes");
    CHECK(readable(2h + 13min) == "2 h 13 min" && readable(47h) == "47 h 0 min", "hours");
    CHECK(readable(49h) == "2 days 1 h", "days");
}

W::RunStart panicked() {
    return {.by       = StartedBy::watchdog,
            .before   = RunEnded::panic,
            .failures = 1,
            .core     = 1,
            .pc       = 0x1001'2344,
            .code     = 5,
            .part     = {},
            .lasted   = 2h + 13min};
}

void starts() {
    auto start = panicked();
    CHECKF(startText(start)
             == "a panic in its own firmware (cause 0x00000005 at pc 0x10012344 on core 1, 2 h 13 min into that "
                "run), started again by its watchdog",
           "a panic: its cause, its place, the core, when (%s)",
           startText(start).c_str());
    start.before   = RunEnded::fault;
    start.lasted   = {};
    start.failures = 3;
    CHECKF(startText(start)
             == "a fault in its own firmware (CFSR 0x00000005 at pc 0x10012344 on core 1), started again by its "
                "watchdog; 3 runs in a row ended in such a failure",
           "a fault, the third run in a row (%s)",
           startText(start).c_str());
    start = {.by       = StartedBy::watchdog,
             .before   = RunEnded::starved,
             .failures = 1,
             .core     = 0,
             .pc       = 0,
             .code     = 0,
             .part     = "net",
             .lasted   = {}};
    CHECKF(
      startText(start)
        == "a hang of its own firmware (\"net\" no longer reported), started again by its watchdog",
      "a part that hung: its name (%s)",
      startText(start).c_str());
    start.part.clear();
    CHECK(startText(start).contains("(a part of it no longer reported)"), "one without a name");
    start = {.by       = StartedBy::software,
             .before   = RunEnded::planned,
             .failures = 0,
             .core     = 0,
             .pc       = 0,
             .code     = 0,
             .part     = {},
             .lasted   = {}};
    CHECK(startText(start) == "a restart it was asked for" && !failed(start), "one asked for");
    start.before = RunEnded::unknown;
    for(auto const& [by, text, wrong] :
        {
          std::tuple{  StartedBy::powerOn,                         "power on", false},
          std::tuple{ StartedBy::brownOut,        "a brown-out of its supply",  true},
          std::tuple{StartedBy::resetLine,                    "its reset pin", false},
          std::tuple{ StartedBy::watchdog,                     "its watchdog",  true},
          std::tuple{ StartedBy::software,               "a reset of its own", false},
          std::tuple{ StartedBy::debugger, "a debugger on its own debug port", false},
          std::tuple{  StartedBy::unknown,                 "an unknown reset", false}
    })
    {
        start.by = by;
        CHECKF(startText(start) == text && failed(start) == wrong,
               "no record of the run before, by %s: %s",
               std::string{nameOf(by)}.c_str(),
               startText(start).c_str());
    }
}

W::Welcome welcomeOf(std::uint32_t      run,
                     W::RunStart const& start,
                     ProbeTime          uptime = 3200ms) {
    return {.session = 1,
            .serial  = 0x1234'5678,
            .run     = run,
            .build   = "a build",
            .uptime  = uptime,
            .freed   = {},
            .start   = start};
}

// A printer's first look at a probe says only a run whose predecessor failed; a restart since its last look always.
void restarts() {
    W::RunStart const powerOn{.by       = StartedBy::powerOn,
                              .before   = RunEnded::unknown,
                              .failures = 0,
                              .core     = 0,
                              .pc       = 0,
                              .code     = 0,
                              .part     = {},
                              .lasted   = {}};
    SelfNews          news;
    CHECK(!news.welcome(welcomeOf(1, powerOn)), "a probe that was switched on: nothing to say");
    CHECK(!news.welcome(welcomeOf(1, powerOn)), "the same run again: nothing");
    auto const again = news.welcome(welcomeOf(2, panicked()));
    CHECKF(again && again->error
             && again->text.contains("the probe restarted 3.2 s ago: a panic in its own firmware"),
           "a restart since the last look, with its cause (%s)",
           again ? again->text.c_str() : "nothing");
    CHECK(!news.welcome(welcomeOf(2, panicked())), "said once");
    auto asked      = powerOn;
    asked.before    = RunEnded::planned;
    auto const plan = news.welcome(welcomeOf(3, asked));
    CHECK(plan && !plan->error && plan->text.contains("a restart it was asked for"),
          "one that was asked for: said, no error");

    SelfNews   later;
    auto const history = later.welcome(welcomeOf(7, panicked(), 90min));
    CHECKF(history && !history->error
             && history->text.contains(
               "the probe's run began 90 min 0 s before this printer connected, after a panic"),
           "a panic before the printer's first look: said as history (%s)",
           history ? history->text.c_str() : "nothing");
}

W::ProbeHealth healthAt(ProbeTime at) {
    W::ProbeHealth health{};
    health.at = at;
    health.stacks.push_back(W::StackUse{.used = 1000, .size = 4096});
    health.stacks.push_back(W::StackUse{.used = 3000, .size = 4096});
    return health;
}

// Of the health only what is wrong is said: at once, then once in ten minutes of the probe's time with what came in
// between.
void health() {
    SelfNews news;
    static_cast<void>(news.welcome(welcomeOf(1, panicked())));
    auto look = healthAt(1s);
    CHECK(news.health(look, 0).empty(), "nothing wrong: nothing said");

    look.at             = 31s;
    look.burstsTimedOut = 1;
    look.samplesLost    = 2;
    look.untold         = 1;
    auto const first    = news.health(look, 3);
    CHECKF(first.size() == 3, "three things: %zu lines", first.size());
    CHECK(first.size() == 3 && first[0].error && first[0].text.contains("1 message for its clients")
            && !first[1].error && first[1].text.contains("1 timed out, 2 with lost samples")
            && !first[2].error && first[2].text.contains("slowed SWCLK 3 times"),
          "messages without room, the debug wires, the clock");
    CHECK(news.health(look, 3).empty(), "the same counts: said already");

    look.at             = 61s;
    look.burstsTimedOut = 5;
    CHECK(news.health(look, 3).empty(), "more of it within ten minutes: kept for the next line");
    look.at          = 31s + 10min;
    auto const later = news.health(look, 3);
    CHECK(later.size() == 1 && later[0].text.contains("4 timed out, 0 with lost samples"),
          "then with all that came in between");

    look.stacks[1].used = 3600;
    auto const stack    = news.health(look, 3);
    CHECKF(stack.size() == 1 && stack[0].error
             && stack[0].text.contains("core 1 has used 3600 of the 4096 B of its stack"),
           "less than an eighth of a stack free: said (%zu lines)",
           stack.size());
    look.stacks[1].used = 3700;
    CHECK(news.health(look, 3).empty(), "once a run");
    static_cast<void>(news.welcome(welcomeOf(2, panicked())));
    auto const next = news.health(look, 3);
    CHECK(next.size() == 1 && next[0].text.contains("core 1"),
          "the next run's first answer: the stack again, its counts are the ones to start from");

    uc_log::printer::Clock::time_point const now{1h};
    SelfNews                                 due;
    CHECK(due.healthDue(now) && !due.healthDue(now + 29s) && due.healthDue(now + 30s),
          "asked every 30 s");
}

void lines() {
    auto before                         = healthAt(1s);
    auto now                            = healthAt(3s);
    before.turns                        = 0xFFFF'FFF0U;   // the counts go round
    now.turns                           = 0x0000'0010U + 80'000U;
    now.netTurns                        = 30'000;
    now.looks                           = 2'000;
    now.heldBack                        = 9;
    now.dmaStuck                        = 1;
    auto const                     said = healthLines(now, before);
    std::vector<std::string> const expected{
      "loops: 40016 turns/s, the network's 15000 turns/s, 1000 looks/s at the target's rings",
      "core 0's stack: 1000 of 4096 B used at most",
      "core 1's stack: 3000 of 4096 B used at most",
      "log held back by a client that was behind: 9 turns; messages without room: 0",
      "debug wires' driver: 0 bursts timed out, 0 lost samples, 1 times a DMA channel stuck"};
    CHECKF(said == expected, "the health, line by line (%s)", said.empty() ? "" : said[0].c_str());
    CHECK(perSecond(now, now, &W::ProbeHealth::turns) == 0, "no time between two answers: no rate");
    auto const json = selfJson(panicked(), Counters{}, now, before);
    CHECKF(
      json
        == R"("started_by":"watchdog","run_before":"panic","failures":1,"failed_core":1,)"
           R"("failed_pc":"0x10012344","failed_code":"0x00000005","failed_part":"",)"
           R"("turns_per_s":40016,"net_turns_per_s":15000,"looks_per_s":1000,"held_back":9,"untold":0,)"
           R"("bursts_timed_out":0,"samples_lost":0,"dma_stuck":1,"slower_steps":0,)"
           R"("stacks":[{"used":1000,"size":4096},{"used":3000,"size":4096}])",
      "as members of a JSON object (%s)",
      json.c_str());
    auto quoted = panicked();
    quoted.part = "a\"b\\c\n";
    CHECK(selfJson(quoted, Counters{}, now, before).contains(R"("failed_part":"a?b?c?")"),
          "a part's name: nothing a JSON string does not take");
}

void held() {
    auto const text
      = heldText({.length = 320ms, .times = 2, .ring = 0, .waiting = 4095, .size = 4096});
    CHECKF(text.contains("could not read the target for 320 ms (2 times)")
             && text.contains("Up ring 0 had 4095 of 4096 B waiting")
             && text.contains("not for the firmware"),
           "how long, how full, whose fault (%s)",
           text.c_str());
    CHECK(
      !heldText({.length = 1s, .times = 1, .ring = 0, .waiting = 1, .size = 2}).contains("times"),
      "one stretch: no count");
    CHECK(heldText({.length = 0ms, .times = 1, .ring = 0, .waiting = 1, .size = 2})
            .contains("could not read the target for less than 1 ms:"),
          "a stretch under a millisecond is no 0 ms");

    uc_log::printer::Clock::time_point const from{1h};
    HeldNews                                 news;
    CHECK(!news.due(from) && !news.rest(), "nothing told: nothing to say");
    news.add({.length = 100ms, .times = 1, .ring = 0, .waiting = 900, .size = 1024});
    auto const first = news.due(from);
    CHECK(first && first->contains("for 100 ms:"), "the first at once");
    news.add({.length = 20ms, .times = 1, .ring = 0, .waiting = 800, .size = 1024});
    news.add({.length = 30ms, .times = 2, .ring = 1, .waiting = 250, .size = 256});
    news.add({.length = 40ms, .times = 1, .ring = 2, .waiting = 1000, .size = 4096});
    CHECK(!news.due(from + 9s), "then not before ten seconds are over");
    auto const sum = news.due(from + 10s);
    CHECK(sum && sum->contains("for 90 ms (4 times)")
            && sum->contains("Up ring 1 had 250 of 256 B waiting"),
          "what came since, by the ring that was fullest");
    CHECK(!news.due(from + 30s), "said once");
    news.add({.length = 5ms, .times = 1, .ring = 0, .waiting = 1, .size = 2});
    auto const rest = news.rest();
    CHECK(rest && rest->contains("for 5 ms:") && !news.rest(), "the log ends: what is left");
}

}   // namespace

int main() {
    times();
    starts();
    restarts();
    health();
    lines();
    held();
    return uc_log::test::report();
}
