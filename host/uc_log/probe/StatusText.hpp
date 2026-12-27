#pragma once
// What a Kvasir debug probe says of itself, in words: why its run began and how the run before it ended
// (uc_log/probe/Wire.hpp: RunStart, in every Welcome), how it does (ProbeHealth, a Health request's answer) and that
// the target could not log because the probe was held back (RttHeld). For the printer's status lines and for
// uc_log_probe_tool's status: the same words in both.
//
// SelfNews keeps what a printer has said of it, across its connections: a restart is said once, with its cause; of the
// health only what is wrong, as the counts grow.
#include "uc_log/printer/Clock.hpp"
#include "uc_log/probe/HostWire.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fmt/format.h>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uc_log::probe {

/// A time as a person reads it: "820 ms", "3.2 s", "2 h 13 min".
inline std::string readable(std::chrono::microseconds time) {
    using namespace std::chrono_literals;
    auto const ms = std::chrono::duration_cast<std::chrono::milliseconds>(time);
    if(ms < 1s) { return fmt::format("{} ms", ms.count()); }
    if(ms < 2min) { return fmt::format("{}.{} s", ms / 1s, (ms % 1s) / 100ms); }
    if(ms < 2h) { return fmt::format("{} min {} s", ms / 1min, (ms % 1min) / 1s); }
    if(ms < 48h) { return fmt::format("{} h {} min", ms / 1h, (ms % 1h) / 1min); }
    return fmt::format("{} days {} h", ms / 24h, (ms % 24h) / 1h);
}

constexpr std::string_view describe(StartedBy by) {
    switch(by) {
    case StartedBy::unknown:   return "an unknown reset";
    case StartedBy::powerOn:   return "power on";
    case StartedBy::brownOut:  return "a brown-out of its supply";
    case StartedBy::resetLine: return "its reset pin";
    case StartedBy::watchdog:  return "its watchdog";
    case StartedBy::software:  return "a reset of its own";
    case StartedBy::debugger:  return "a debugger on its own debug port";
    }
    return "an unknown reset";
}

/// The two as a script reads them (uc_log_probe_tool status --json).
constexpr std::string_view nameOf(StartedBy by) {
    switch(by) {
    case StartedBy::unknown:   return "unknown";
    case StartedBy::powerOn:   return "power_on";
    case StartedBy::brownOut:  return "brown_out";
    case StartedBy::resetLine: return "reset_line";
    case StartedBy::watchdog:  return "watchdog";
    case StartedBy::software:  return "software";
    case StartedBy::debugger:  return "debugger";
    }
    return "unknown";
}

constexpr std::string_view nameOf(RunEnded ended) {
    switch(ended) {
    case RunEnded::unknown: return "unknown";
    case RunEnded::planned: return "planned";
    case RunEnded::panic:   return "panic";
    case RunEnded::fault:   return "fault";
    case RunEnded::starved: return "starved";
    }
    return "unknown";
}

/// Whether the run before ended as it should not have: the probe's own firmware failed, or its watchdog had to end it.
constexpr bool failed(HostWire::RunStart const& start) {
    switch(start.before) {
    case RunEnded::panic:
    case RunEnded::fault:
    case RunEnded::starved: return true;
    case RunEnded::planned: return false;
    case RunEnded::unknown: break;
    }
    return start.by == StartedBy::watchdog || start.by == StartedBy::brownOut;
}

/// Why the probe's run began: "a restart it was asked for", "a panic in its own firmware (cause 0x00000005 at pc
/// 0x10012344 on core 1, 2 h 13 min into that run), started again by its watchdog".
inline std::string startText(HostWire::RunStart const& start) {
    auto const into
      = start.lasted ? fmt::format(", {} into that run", readable(*start.lasted)) : std::string{};
    auto const inARow = start.failures > 1
                        ? fmt::format("; {} runs in a row ended in such a failure", start.failures)
                        : std::string{};
    auto const by     = fmt::format(", started again by {}", describe(start.by));
    switch(start.before) {
    case RunEnded::planned: return "a restart it was asked for";
    case RunEnded::panic:
        return fmt::format(
          "a panic in its own firmware (cause {:#010x} at pc {:#010x} on core {}{}){}{}",
          start.code,
          start.pc,
          start.core,
          into,
          by,
          inARow);
    case RunEnded::fault:
        return fmt::format(
          "a fault in its own firmware (CFSR {:#010x} at pc {:#010x} on core {}{}){}{}",
          start.code,
          start.pc,
          start.core,
          into,
          by,
          inARow);
    case RunEnded::starved:
        return fmt::format("a hang of its own firmware ({} no longer reported{}){}{}",
                           start.part.empty() ? std::string{"a part of it"}
                                              : fmt::format("{:?}", start.part),
                           into,
                           by,
                           inARow);
    case RunEnded::unknown: break;
    }
    return std::string{describe(start.by)};
}

/// How often a second `count` went up between two answers of one run of the probe; 0 where no time lies between them.
/// (The counts go round at 2^32: their difference is right all the same.)
inline std::uint64_t perSecond(HostWire::ProbeHealth const& now,
                               HostWire::ProbeHealth const& before,
                               std::uint32_t HostWire::ProbeHealth::* count) {
    if(now.at <= before.at) { return 0; }
    auto const up = static_cast<std::uint32_t>(now.*count - before.*count);
    return std::uint64_t{up} * std::uint64_t{ProbeTime::period::den} / (now.at - before.at).count();
}

/// How the probe does, a line for each thing: how fast its loops turned between two answers of the same run, and the
/// counts since its start.
inline std::vector<std::string> healthLines(HostWire::ProbeHealth const& now,
                                            HostWire::ProbeHealth const& before) {
    std::vector<std::string> out;
    out.push_back(
      fmt::format("loops: {} turns/s, the network's {} turns/s, {} looks/s at the target's rings",
                  perSecond(now, before, &HostWire::ProbeHealth::turns),
                  perSecond(now, before, &HostWire::ProbeHealth::netTurns),
                  perSecond(now, before, &HostWire::ProbeHealth::looks)));
    for(std::size_t core = 0; core != now.stacks.size(); ++core) {
        out.push_back(fmt::format("core {}'s stack: {} of {} B used at most",
                                  core,
                                  now.stacks[core].used,
                                  now.stacks[core].size));
    }
    out.push_back(
      fmt::format("log held back by a client that was behind: {} turns; messages without room: {}",
                  now.heldBack,
                  now.untold));
    out.push_back(fmt::format(
      "debug wires' driver: {} bursts timed out, {} lost samples, {} times a DMA channel stuck",
      now.burstsTimedOut,
      now.samplesLost,
      now.dmaStuck));
    return out;
}

/// What the probe's debug port layer counted since its start, one line.
inline std::string countersText(Counters const& c) {
    return fmt::format(
      "debug port: brought up {} times, {} WAITs, {} accesses refused, {} parity errors, {} "
      "transfers without an answer, SWCLK slowed {} times",
      c.attaches,
      c.waits,
      c.accessFaults,
      c.parityErrors,
      c.noAnswers,
      c.slowerSteps);
}

/// The same three as members of a JSON object, for a script: `"started_by":...` to the counts.
inline std::string selfJson(HostWire::RunStart const&    start,
                            Counters const&              counters,
                            HostWire::ProbeHealth const& now,
                            HostWire::ProbeHealth const& before) {
    // a probe's own word for a part of it: letters a JSON string takes as they are
    std::string part;
    for(char const c : start.part) {
        part += c >= ' ' && c <= '~' && c != '"' && c != '\\' ? c : '?';
    }
    std::string stacks;
    for(auto const& stack : now.stacks) {
        stacks += fmt::format("{}{{\"used\":{},\"size\":{}}}",
                              stacks.empty() ? "" : ",",
                              stack.used,
                              stack.size);
    }
    return fmt::format(
      "\"started_by\":\"{}\",\"run_before\":\"{}\",\"failures\":{},\"failed_core\":{},"
      "\"failed_pc\":\"{:#010x}\",\"failed_code\":\"{:#010x}\",\"failed_part\":\"{}\","
      "\"turns_per_s\":{},\"net_turns_per_s\":{},\"looks_per_s\":{},\"held_back\":{},\"untold\":{},"
      "\"bursts_timed_out\":{},\"samples_lost\":{},\"dma_stuck\":{},\"slower_steps\":{},\"stacks\":"
      "[{}]",
      nameOf(start.by),
      nameOf(start.before),
      start.failures,
      start.core,
      start.pc,
      start.code,
      part,
      perSecond(now, before, &HostWire::ProbeHealth::turns),
      perSecond(now, before, &HostWire::ProbeHealth::netTurns),
      perSecond(now, before, &HostWire::ProbeHealth::looks),
      now.heldBack,
      now.untold,
      now.burstsTimedOut,
      now.samplesLost,
      now.dmaStuck,
      counters.slowerSteps,
      stacks);
}

/// What a client is told of a stretch in which the probe could not read the target (RttHeld).
inline std::string heldText(HostWire::RttHeld const& held) {
    return fmt::format(
      "⚠ the probe could not read the target for {}{}: this printer, or another one on the probe, "
      "was behind with the log. Up ring {} had {} of {} B waiting by then - lines missing here are "
      "missing for that, not for the firmware",
      held.length < std::chrono::milliseconds{1} ? std::string{"less than 1 ms"}
                                                 : readable(held.length),
      held.times > 1 ? fmt::format(" ({} times)", held.times) : std::string{},
      held.ring,
      held.waiting,
      held.size);
}

/// The stretches in which the probe could not read the target (RttHeld) as a printer says them, kept from one
/// connection to the next: the first at once, then what came since at most every sayAgain - a printer that stays behind
/// is told of it about once a second. A message about several names the ring that was fullest by then.
class HeldNews {
public:
    using Clock = uc_log::printer::Clock;

    static constexpr std::chrono::seconds sayAgain{10};

    void add(HostWire::RttHeld const& held) {
        sum_.length += held.length;
        sum_.times += held.times;
        // (waiting / size of the two, without a division)
        if(sum_.size == 0
           || std::uint64_t{held.waiting} * sum_.size > std::uint64_t{sum_.waiting} * held.size)
        {
            sum_.ring    = held.ring;
            sum_.waiting = held.waiting;
            sum_.size    = held.size;
        }
    }

    /// What there is to say `now`, if it is time for it.
    [[nodiscard]] std::optional<std::string> due(Clock::time_point now) {
        if(sum_.times == 0 || (again_ && now < *again_)) { return std::nullopt; }
        again_ = now + sayAgain;
        return rest();
    }

    /// What is not said yet, whenever that is: where the log ends.
    [[nodiscard]] std::optional<std::string> rest() {
        if(sum_.times == 0) { return std::nullopt; }
        return heldText(std::exchange(sum_, {}));
    }

private:
    HostWire::RttHeld                sum_{};
    std::optional<Clock::time_point> again_{};
};

/// What a printer says of its probe itself, kept from one connection to the next.
class SelfNews {
public:
    struct Line {
        std::string text;
        bool        error{};
    };

    /// How long between two looks at the health (Health requests) and between two lines about the same count.
    static constexpr std::chrono::seconds healthEvery{30};
    static constexpr std::chrono::minutes sayAgain{10};

    /// The Welcome of a new connection: a run of the probe this printer has not seen is said - one that began since its
    /// last look with its cause, one from before it only where the run in front of it failed.
    std::optional<Line> welcome(HostWire::Welcome const& welcome) {
        bool const sameProbe = seen_ && seen_->serial == welcome.serial;
        if(sameProbe && seen_->run == welcome.run) { return std::nullopt; }
        seen_          = Seen{.serial = welcome.serial, .run = welcome.run};
        health_        = {};
        noLineSaid_    = noLineSaid_ && sameProbe;
        auto const why = startText(welcome.start);
        if(!sameProbe) {
            if(!failed(welcome.start)) { return std::nullopt; }
            return Line{.text = fmt::format(
                          "the probe's run began {} before this printer connected, after {}",
                          readable(welcome.uptime),
                          why),
                        .error = false};
        }
        bool const asked = welcome.start.before == RunEnded::planned;
        return Line{.text  = fmt::format("{}the probe restarted {} ago: {}",
                                         asked ? "" : "⚠ ",
                                         readable(welcome.uptime),
                                         why),
                    .error = !asked};
    }

    /// A pulse of the probe's reset line reset the target (`wired`), or did not: whether that is to be said - once,
    /// until a pulse works.
    [[nodiscard]] bool lineNews(bool wired) {
        bool const said = std::exchange(noLineSaid_, !wired);
        return !wired && !said;
    }

    /// Whether it is time for a look at the probe's health, and noted as made.
    bool healthDue(uc_log::printer::Clock::time_point now) {
        if(looked_ && now - *looked_ < healthEvery) { return false; }
        looked_ = now;
        return true;
    }

    /// An answer to a Health request, and the probe's count of the times it slowed SWCLK (Counters::slowerSteps): what
    /// has gone wrong since the last ones. The first of a run says only what stands wrong now (a stack nearly full).
    std::vector<Line> health(HostWire::ProbeHealth const& now,
                             std::uint32_t                slowerSteps) {
        std::vector<Line> out;
        for(std::size_t core = 0; core != std::min(now.stacks.size(), health_.stackSaid.size());
            ++core)
        {
            auto const& stack = now.stacks[core];
            if(health_.stackSaid[core]
               || stack.size - std::min(stack.used, stack.size) >= stack.size / 8U)
            {
                continue;
            }
            health_.stackSaid[core] = true;
            out.push_back({.text = fmt::format(
                             "⚠ the probe's core {} has used {} of the {} B of its stack: its "
                             "firmware may fail soon",
                             core,
                             stack.used,
                             stack.size),
                           .error = true});
        }
        if(!health_.said) {
            health_.said       = now;
            health_.slowerSaid = slowerSteps;
            return out;
        }
        auto&      said  = *health_.said;
        auto const grown = [&](std::uint32_t HostWire::ProbeHealth::* count) {
            return static_cast<std::uint32_t>(now.*count - said.*count);
        };
        if(auto const lost = grown(&HostWire::ProbeHealth::untold);
           lost != 0 && due(health_.untoldAt, now.at))
        {
            said.untold = now.untold;
            out.push_back(
              {.text  = fmt::format("⚠ the probe had {} message{} for its clients and no room for "
                                    "{} (a session's end, an event of the target): not told",
                                    lost,
                                    lost == 1 ? "" : "s",
                                    lost == 1 ? "it" : "them"),
               .error = true});
        }
        auto const timedOut = grown(&HostWire::ProbeHealth::burstsTimedOut);
        auto const samples  = grown(&HostWire::ProbeHealth::samplesLost);
        auto const stuck    = grown(&HostWire::ProbeHealth::dmaStuck);
        if((timedOut != 0 || samples != 0 || stuck != 0) && due(health_.driverAt, now.at)) {
            said.burstsTimedOut = now.burstsTimedOut;
            said.samplesLost    = now.samplesLost;
            said.dmaStuck       = now.dmaStuck;
            out.push_back({.text = fmt::format(
                             "the probe repeated bursts on the debug wires: {} timed out, {} with "
                             "lost samples, {} times a DMA channel stuck",
                             timedOut,
                             samples,
                             stuck),
                           .error = false});
        }
        if(auto const slower = slowerSteps - health_.slowerSaid;
           slower != 0 && due(health_.slowerAt, now.at))
        {
            health_.slowerSaid = slowerSteps;
            out.push_back(
              {.text = fmt::format(
                 "the probe slowed SWCLK {} time{}: the target or its wires did not take "
                 "the clock asked for (--speed, or the probe's own bound, below it "
                 "saves the tries)",
                 slower,
                 slower == 1 ? "" : "s"),
               .error = false});
        }
        return out;
    }

private:
    struct Seen {
        std::uint32_t serial{};
        std::uint32_t run{};
    };

    // of the run seen last: the counts up to which was said, and when (the probe's time)
    struct Said {
        std::optional<HostWire::ProbeHealth> said{};
        std::uint32_t                        slowerSaid{};
        std::optional<ProbeTime>             untoldAt{};
        std::optional<ProbeTime>             driverAt{};
        std::optional<ProbeTime>             slowerAt{};
        std::array<bool, Limit::cores>       stackSaid{};
    };

    // a line about a count: at once the first time, then once in sayAgain with what came in between
    static bool due(std::optional<ProbeTime>& last,
                    ProbeTime                 now) {
        if(last && now - *last < sayAgain) { return false; }
        last = now;
        return true;
    }

    std::optional<Seen>                               seen_{};
    Said                                              health_{};
    std::optional<uc_log::printer::Clock::time_point> looked_{};
    bool                                              noLineSaid_{};   // lineNews
};

}   // namespace uc_log::probe
