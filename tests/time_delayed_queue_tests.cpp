// uc_log::printer::TimeDelayedQueue, the merge between the RTT reader and the .rttlog / control socket / gui: a
// channel's lines never change order, nothing is lost or doubled, channels merge by target time
// within the delay, nothing waits past delay + maxHold, and the destructor hands out the rest.
#include "support/Check.hpp"
#include "support/CheckFmt.hpp"
#include "uc_log/printer/TimeDelayedQueue.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fmt/ranges.h>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace {
using Clock = uc_log::printer::Clock;

struct Line {
    int               channel{};
    std::int64_t      time{};   // the target's time: per channel, restarts at a reboot
    int               seq{};    // per channel, in the order the reader appended it
    Clock::time_point appended{};
};

struct Out {
    Line              line;
    Clock::time_point handedOut;
};

struct Collector {
    std::mutex       mutex;
    std::vector<Out> out;
};

// a queue that records what it hands out, with test-sized windows
struct Harness {
    Collector collector;
    std::optional<uc_log::printer::TimeDelayedQueue<
      Line,
      std::int64_t (*)(Line const&),
      int (*)(Line const&),
      std::function<void(std::chrono::system_clock::time_point, Line const&)>>>
      queue;

    Harness(std::chrono::milliseconds delay,
            std::chrono::milliseconds maxHold) {
        queue.emplace(
          +[](Line const& l) { return l.time; },
          +[](Line const& l) { return l.channel; },
          std::function<void(std::chrono::system_clock::time_point, Line const&)>{
            [this](std::chrono::system_clock::time_point, Line const& l) {
                std::scoped_lock<std::mutex> const lock{collector.mutex};
                collector.out.push_back({l, Clock::now()});
            }},
          delay,
          maxHold);
    }

    void append(Line l) {
        l.appended = Clock::now();
        uc_log::test::need(queue, "the queue").append(l);
    }

    std::vector<Out> finish() {
        queue.reset();   // the destructor hands out the rest
        return collector.out;
    }
};

// every appended line exactly once, and each channel's lines in the order they were appended
bool perChannelIntact(std::vector<Out> const& out,
                      std::map<int,
                               int> const&    appendedPerChannel,
                      char const*             what) {
    std::map<int, int> next;
    bool               ok = true;
    for(auto const& o : out) {
        int& expected = next[o.line.channel];
        if(o.line.seq != expected) {
            std::printf("  %s: channel %d gave #%d where #%d was next\n",
                        what,
                        o.line.channel,
                        o.line.seq,
                        expected);
            ok = false;
        }
        expected = o.line.seq + 1;
    }
    for(auto const& [channel, count] : appendedPerChannel) {
        if(next[channel] != count) {
            std::printf("  %s: channel %d handed out %d of %d\n",
                        what,
                        channel,
                        next[channel],
                        count);
            ok = false;
        }
    }
    return ok && out.size() == [&] {
        std::size_t n = 0;
        for(auto const& [c, count] : appendedPerChannel) { n += static_cast<std::size_t>(count); }
        return n;
    }();
}

// A printer start: the rings' backlog in several reads, one channel far ahead of the others.
void backlogBurst() {
    Harness            h{200ms, 1000ms};
    std::map<int, int> count;
    std::int64_t       t = 1'000'000'000;
    for(int chunk = 0; chunk != 6; ++chunk) {
        for(int channel = 0; channel != 4; ++channel) {
            for(int i = 0; i != 150; ++i) {
                // channel clocks seconds apart: target time and arrival disagree
                h.append({channel,
                          t + (3 - channel) * 10'000'000'000LL + i * 1000LL + chunk * 1'000'000LL,
                          count[channel]++});
            }
        }
        // part of the queue is due, part not
        Clock::sleep_for(60ms);
    }
    // handed out by the queue's own thread, not the destructor
    Clock::sleep_for(400ms);
    auto const out = h.finish();
    CHECK(perChannelIntact(out, count, "backlog burst"),
          "backlog burst: per channel in order, all");
}

// Random reads: chunks of any size, pauses, per-channel clocks with offsets and reboots (the time
// falls back to 0), several seeds.
void randomReads() {
    for(unsigned seed = 1; seed != 9; ++seed) {
        std::mt19937                       random{seed};
        Harness                            h{20ms, 100ms};
        std::map<int, int>                 count;
        std::map<int, std::int64_t>        clock;
        std::uniform_int_distribution<int> channelOf{0, 3};
        std::uniform_int_distribution<int> chunk{1, 300};
        std::uniform_int_distribution<int> pause{0, 12};
        std::uniform_int_distribution<int> step{0, 50'000};
        std::uniform_int_distribution<int> reboot{0, 40};
        for(int c = 0; c != 4; ++c) { clock[c] = c * 5'000'000'000LL; }
        for(int read = 0; read != 120; ++read) {
            int const channel = channelOf(random);
            if(reboot(random) == 0) { clock[channel] = 0; }
            for(int i = chunk(random); i != 0; --i) {
                clock[channel] += step(random);
                h.append({channel, clock[channel], count[channel]++});
            }
            Clock::sleep_for(std::chrono::milliseconds{pause(random)});
        }
        auto const out = h.finish();
        CHECK(perChannelIntact(out, count, "random reads"),
              "random reads: per channel in order, all");
    }
}

// Lines read out of target-time order across channels, all within the delay: handed out merged.
void mergesByTime() {
    Harness            h{100ms, 1000ms};
    std::map<int, int> count;
    std::mt19937       random{42};
    std::int64_t       t = 0;
    for(int round = 0; round != 10; ++round) {
        // one round: each channel's next lines, the channels read in random order
        std::vector<std::vector<Line>> perChannel(3);
        for(int i = 0; i != 60; ++i) {
            int const channel = i % 3;
            perChannel[static_cast<std::size_t>(channel)].push_back(
              {channel, t++, count[channel]++});
        }
        std::vector<int> order{0, 1, 2};
        std::ranges::shuffle(order, random);
        for(int const channel : order) {
            for(auto const& l : perChannel[static_cast<std::size_t>(channel)]) { h.append(l); }
        }
        Clock::sleep_for(20ms);
    }
    Clock::sleep_for(300ms);
    auto const out = h.finish();
    CHECK(perChannelIntact(out, count, "merge"), "merge: per channel in order, all");
    CHECK(std::ranges::is_sorted(out, {}, [](Out const& o) { return o.line.time; }),
          "merge: target time never goes back across channels");
}

// A channel whose clock is far behind (a rebooted core) must not hold another's lines forever.
void noStarvation() {
    Harness            h{20ms, 100ms};
    std::map<int, int> count;
    h.append({0, 900'000'000'000, count[0]++});   // far ahead in target time
    auto const   start = Clock::now();
    std::int64_t t     = 0;
    while(Clock::now() - start < 600ms) {   // the other channel: always a fresh, earlier line
        h.append({1, t += 1000, count[1]++});
        Clock::sleep_for(2ms);
    }
    auto const out = h.finish();
    CHECK(perChannelIntact(out, count, "starvation"), "starvation: per channel in order, all");
    auto const ahead = std::ranges::find_if(out, [](Out const& o) { return o.line.channel == 0; });
    CHECK(ahead != out.end() && ahead->handedOut - ahead->line.appended < 400ms,
          "starvation: waits delay + maxHold, not until the other channel is quiet");
}

// No line waits longer than delay + maxHold + the loop's 50 ms (and some scheduling).
void boundedLatency() {
    Harness            h{20ms, 100ms};
    std::map<int, int> count;
    std::mt19937       random{7};
    for(int i = 0; i != 2000; ++i) {
        int const channel = static_cast<int>(random() % 3);
        h.append({channel, static_cast<std::int64_t>(random() % 1'000'000), count[channel]++});
        if(i % 50 == 0) { Clock::sleep_for(5ms); }
    }
    Clock::sleep_for(400ms);
    auto const out = h.finish();
    auto const worst
      = std::ranges::max(out, {}, [](Out const& o) { return o.handedOut - o.line.appended; });
    CHECK(perChannelIntact(out, count, "latency"), "latency: per channel in order, all");
    CHECK(worst.handedOut - worst.line.appended < 350ms, "latency: bounded");
}

// The printer stopping: whatever is queued is handed out, not dropped.
void destructorHandsOutTheRest() {
    Harness            h{200ms, 1000ms};
    std::map<int, int> count;
    for(int i = 0; i != 500; ++i) { h.append({i % 2, 1000 - i, count[i % 2]++}); }
    auto const out = h.finish();   // at once: nothing can be due yet
    CHECK(out.size() == 500, "shutdown: all 500 handed out");
    CHECK(perChannelIntact(out, count, "shutdown"), "shutdown: per channel in order");
}

// A reset between two sessions: the old boot's last lines (late target times) are still queued on channel 0 when the
// new boot's first lines (times from 0) come on channel 1. flush() at the session start hands the old ones out
// first; without it the merge puts the new boot in front of the old boot's tail.
void flushAtSessionStart() {
    for(bool const flushed : {false, true}) {
        Harness h{200ms, 1000ms};
        for(int i = 0; i != 5; ++i) { h.append({0, 600'000 + i, i}); }   // the old boot, 600 s in
        if(flushed) { uc_log::test::need(h.queue, "the queue").flush(); }
        for(int i = 0; i != 5; ++i) { h.append({1, 1 + i, i}); }   // the new boot
        auto const out      = h.finish();
        bool       oldFirst = out.size() == 10;
        for(std::size_t i = 0; i < out.size(); ++i) {
            oldFirst = oldFirst && (out[i].line.channel == 0) == (i < 5);
        }
        if(flushed) {
            CHECK(oldFirst, "flush: the old session's lines come out before the new one's");
        } else {
            CHECK(!oldFirst, "without flush the new boot sorts first (what flush is for)");
        }
    }
}

// A fence runs once every line appended in front of it is handed out - what the printer's place in a probe's stream is
// kept by: the log file's rows written in the fence have every line the place covers - and it changes nothing about
// the merge: the lines on both sides of it wait for the delay and come out by target time.
void fenceBehindItsLines() {
    Harness h{200ms, 1000ms};
    std::vector<std::vector<std::int64_t>>
               seen;   // the times handed out when each fence ran (under the collector's lock)
    auto&      queue = uc_log::test::need(h.queue, "the queue");
    auto const times = [&] {
        std::vector<std::int64_t> t;
        t.reserve(h.collector.out.size());
        for(auto const& o : h.collector.out) { t.push_back(o.line.time); }
        return t;
    };
    using Ahead = std::vector<std::pair<int, std::uint64_t>>;
    std::vector<Ahead> ahead;   // what each fence was told is out of the lines behind it
    auto const         note = [&](auto const& told) {
        std::scoped_lock<std::mutex> const lock{h.collector.mutex};
        seen.push_back(times());
        auto& by = ahead.emplace_back();
        for(auto const& [channel, lines] : told) {
            by.emplace_back(static_cast<int>(channel), lines);
        }
    };
    auto const fences = [&] {
        std::scoped_lock<std::mutex> const lock{h.collector.mutex};
        return seen;
    };
    queue.fence(note);   // nothing in front of it
    Clock::sleep_for(10ms);
    CHECK_EQ(fences().size(), std::size_t{1}, "a fence with nothing in front of it runs at once");
    h.append({0, 10, 0});
    h.append({0, 20, 1});
    queue.fence(note);
    Clock::sleep_for(100ms);
    // a read later: a line of another ring, earlier in the target's time than the last in front of the fence
    h.append({1, 15, 0});
    h.append({1, 30, 1});
    queue.fence(note);
    CHECK_EQ(fences().size(),
             std::size_t{1},
             "the lines in front of it wait for the delay, and the fence for them");
    Clock::sleep_for(400ms);
    CHECK_EQ(fences(),
             (std::vector<std::vector<std::int64_t>>{
               {},
               {10, 15, 20},
               {10, 15, 20, 30}
    }),
             "merged by target time across the fence; each fence right behind the last line in "
             "front of it");
    h.append({0, 40, 2});
    queue.fence(note);
    Clock::sleep_for(100ms);
    h.append(
      {0, 45, 3});   // the first line behind the fence, still waiting when the fence's own is out
    Clock::sleep_for(150ms);
    CHECK_EQ(fences().size(), std::size_t{4}, "a fence does not wait for the line right behind it");
    queue.fence(note);   // behind a line that still waits
    queue.flush();
    CHECK(fences().size() == 5 && fences().back().size() == 6,
          "a flush runs the fences behind its lines");
    {
        std::scoped_lock<std::mutex> const lock{h.collector.mutex};
        CHECK(ahead == (std::vector<Ahead>{{}, {{1, 1}}, {}, {}, {}}),
              "each told how many lines of each channel behind it are out already: 15 of channel 1 "
              "went in front of 20");
    }
    h.append({0, 50, 4});
    queue.fence(note);
    h.append(
      {1, 45, 2});   // out in front of 50, and channel 1 had lines in front of the fence before
    std::map<int, int> const count{
      {0, 5},
      {1, 3}
    };
    CHECK(perChannelIntact(h.finish(), count, "fence"), "fence: every line once, in order");
    CHECK(fences().size() == 6 && fences().back().size() == 8, "and so does the queue's end");
    CHECK(ahead.back()
            == (Ahead{
              {1, 1}
    }),
          "told of the lines behind it alone");
}

// The reader's way through a probe: a fence behind every read, two rings that come in turns 60 ms apart - a ring's
// lines a read later than the other's later ones. The log is in target-time order all the same.
void mergesAcrossFences() {
    Harness            h{200ms, 1000ms};
    auto&              queue = uc_log::test::need(h.queue, "the queue");
    std::map<int, int> count;
    int                fences{};
    for(int read = 0; read != 40; ++read) {
        int const channel = read % 2;
        for(int i = 0; i != 20; ++i) {
            h.append(
              {channel, ((read / 2) * 1000) + (i * 10) + (channel == 0 ? 5 : 0), count[channel]++});
        }
        queue.fence([&fences](auto const& /*ahead*/) { ++fences; });
        Clock::sleep_for(60ms);
    }
    auto const out = h.finish();
    CHECK(perChannelIntact(out, count, "across fences"),
          "across fences: per channel in order, all");
    CHECK(std::ranges::is_sorted(out, {}, [](Out const& o) { return o.line.time; }),
          "across fences: target time never goes back");
    CHECK_EQ(fences, 40, "and every fence ran");
}
}   // namespace

int main(int    argc,
         char** argv) {
    // delay and maxHold on the virtual clock: the queue's thread and this one move it, no machine speed does
    uc_log::printer::VirtualTime const virtualTime;
    return uc_log::test::run(argc,
                             argv,
                             {
                               {      "flushAtSessionStart",       flushAtSessionStart},
                               {             "backlogBurst",              backlogBurst},
                               {              "randomReads",               randomReads},
                               {             "mergesByTime",              mergesByTime},
                               {             "noStarvation",              noStarvation},
                               {           "boundedLatency",            boundedLatency},
                               {"destructorHandsOutTheRest", destructorHandsOutTheRest},
                               {      "fenceBehindItsLines",       fenceBehindItsLines},
                               {       "mergesAcrossFences",        mergesAcrossFences},
    });
}
