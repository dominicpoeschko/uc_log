#pragma once

#include "uc_log/printer/Clock.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <mutex>
#include <stop_token>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace uc_log::printer {

// Merges the log lines of several channels into one time line, handed to `f` from its own thread:
//  1. a channel's lines come out in the order they were appended;
//  2. across channels the smallest target time goes first, after waiting `delay`;
//  3. no line waits longer than `delay + maxHold` (channel clocks are not comparable);
//  4. the destructor hands out everything still queued;
//  5. a fence's function runs once every entry appended in front of it is handed out, right behind the last of them,
//     on the thread that hands them out, in the fences' order. It is no barrier: the merge goes on across it, so
//     entries appended behind it may be handed out in front of it - a fence behind every read of a source that brings
//     its channels in turns would leave rule 2 nothing to merge. Its function is told how many, by channel (rule 1: they
//     are the first ones of that channel behind the fence).
template<typename Entry, typename TimeProjection, typename ChannelProjection, typename Function>
struct TimeDelayedQueue {
private:
    using Clock = printer::Clock;

    struct QEntry {
        Clock::time_point                     arrival;
        std::chrono::system_clock::time_point sysArrival;
        Entry                                 entry;
        std::uint64_t                         sequence{};   // its place in the order of appends
    };

    using ChannelKey = std::remove_cvref_t<std::invoke_result_t<ChannelProjection&, Entry const&>>;

public:
    /// By channel, the entries appended behind a fence that were handed out in front of it (none: not named).
    using Ahead  = std::map<ChannelKey, std::uint64_t>;
    using FenceF = std::function<void(Ahead const&)>;

private:
    struct Channel {
        std::deque<QEntry> waiting{};
        std::uint64_t      appended{};
        std::uint64_t      handedOut{};
    };

    // rule 5: the number of entries appended in front of it, in all and by channel
    struct Fence {
        std::uint64_t                                     count{};
        std::vector<std::pair<ChannelKey, std::uint64_t>> appended{};
        FenceF                                            then{};
    };

    // a fence that passed, with what was handed out in front of it and appended behind
    struct Passed {
        FenceF then{};
        Ahead  ahead{};
    };

    std::map<ChannelKey, Channel>           channels{};
    [[no_unique_address]] TimeProjection    time;
    [[no_unique_address]] ChannelProjection channelOf;
    [[no_unique_address]] Function          f;
    std::chrono::milliseconds               delay;
    std::chrono::milliseconds               maxHold;
    Clock::ConditionVariable                cv;
    std::mutex                              m;
    // one hand-out at a time, from collecting to the last f(): a flush() from another thread must not interleave
    // its batch with the queue thread's
    std::mutex        handOutMutex;
    std::uint64_t     appended{};   // entries appended so far
    std::deque<Fence> fences;
    bool          fenceAppended{};   // under m: a fence the queue's thread has not looked at yet
    Clock::Thread thread;

    // rule 5: no queued entry was appended in front of the `count`th
    [[nodiscard]] bool noneInFront(std::uint64_t count) const {
        return std::ranges::all_of(channels, [count](auto const& channel) {
            auto const& waiting = channel.second.waiting;
            return waiting.empty() || waiting.front().sequence >= count;
        });
    }

    // under m: `fence` with what is handed out so far and was appended behind it
    [[nodiscard]] Passed passed(Fence&& fence) const {
        Passed out{.then = std::move(fence.then), .ahead = {}};
        for(auto const& [key, channel] : channels) {
            auto const before
              = std::ranges::find(fence.appended, key, [](auto const& a) { return a.first; });
            auto const inFront = before == fence.appended.end() ? 0U : before->second;
            if(channel.handedOut > inFront) { out.ahead[key] = channel.handedOut - inFront; }
        }
        return out;
    }

    // `all` ignores the waiting times
    Channel* next(Clock::time_point now,
                  bool              all) {
        Channel*   earliestTime    = nullptr;
        Channel*   earliestArrival = nullptr;
        auto const before          = [this](QEntry const& a, QEntry const& b) {
            auto const ta = std::invoke(time, a.entry);
            auto const tb = std::invoke(time, b.entry);
            return ta < tb || (!(tb < ta) && a.arrival < b.arrival);
        };
        for(auto& [key, channel] : channels) {
            auto const& q = channel.waiting;
            if(q.empty()) { continue; }
            if(earliestTime == nullptr || before(q.front(), earliestTime->waiting.front())) {
                earliestTime = &channel;
            }
            if(earliestArrival == nullptr
               || q.front().arrival < earliestArrival->waiting.front().arrival)
            {
                earliestArrival = &channel;
            }
        }
        if(earliestTime == nullptr || all) { return earliestTime; }
        if(earliestTime->waiting.front().arrival + delay <= now) { return earliestTime; }
        if(earliestArrival->waiting.front().arrival + delay + maxHold <= now) {
            return earliestArrival;
        }
        return nullptr;
    }

    void handOut(bool all) {
        std::scoped_lock<std::mutex> const handOutLock{handOutMutex};
        // the entries and the fences that pass, in the order they are handed out
        std::vector<std::variant<QEntry, Passed>> batch;
        {
            std::scoped_lock<std::mutex> const lock{m};
            auto const                         now = Clock::now();
            fenceAppended                          = false;
            while(true) {
                if(!fences.empty() && noneInFront(fences.front().count)) {
                    batch.emplace_back(passed(std::move(fences.front())));
                    fences.pop_front();
                    continue;
                }
                auto* const q = next(now, all);
                if(q == nullptr) { break; }
                batch.emplace_back(std::move(q->waiting.front()));
                q->waiting.pop_front();
                ++q->handedOut;
            }
        }
        for(auto const& step : batch) {
            if(auto const* const e = std::get_if<QEntry>(&step)) {
                f(e->sysArrival, e->entry);
            } else {
                auto const& fence = std::get<Passed>(step);
                fence.then(fence.ahead);
            }
        }
    }

    void run(std::stop_token const& stoken) {
        while(!stoken.stop_requested()) {
            {
                std::unique_lock<std::mutex> lock{m};
                cv.wait_for(lock, stoken, std::chrono::milliseconds{50}, [this] {
                    return fenceAppended;
                });
            }
            handOut(false);
        }
    }

public:
    TimeDelayedQueue(TimeProjection&&          timeProjection,
                     ChannelProjection&&       channelProjection,
                     Function&&                func,
                     std::chrono::milliseconds delay_   = std::chrono::milliseconds{200},
                     std::chrono::milliseconds maxHold_ = std::chrono::milliseconds{1000})
      : time{std::move(timeProjection)}
      , channelOf{std::move(channelProjection)}
      , f{std::move(func)}
      , delay{delay_}
      , maxHold{maxHold_}
      , thread{std::bind_front(&TimeDelayedQueue::run,
                               this)} {}

    TimeDelayedQueue(TimeDelayedQueue const&)            = delete;
    TimeDelayedQueue& operator=(TimeDelayedQueue const&) = delete;

    // A destructor that cannot throw: what the last hand-out could not pass on is said on stderr (the printer is
    // going down; its message log may be gone already).
    ~TimeDelayedQueue() {
        try {
            thread.request_stop();
            thread.join();
            handOut(true);   // rule 4
        } catch(std::exception const& e) {
            std::fprintf(stderr,
                         "uc_log: the queued lines not handed out at the end: %s\n",
                         e.what());
        } catch(...) { std::fputs("uc_log: the queued lines not handed out at the end\n", stderr); }
    }

    // Hands out everything queued now, in the merge order. For a boundary the times of the channels do not cross:
    // a new session after a reset, whose lines start again at time 0 - left in the queue, the old boot's last lines
    // of one channel would come out AFTER the new boot's first lines of another (a stress test saw 798 records of
    // a new boot in front of the old boot's tail).
    void flush() { handOut(true); }

    template<typename E>
    void append(E&& entry) {
        std::scoped_lock<std::mutex> const lock{m};
        auto const                         key     = std::invoke(channelOf, entry);
        auto&                              channel = channels[key];
        channel.waiting.push_back(QEntry{Clock::now(),
                                         std::chrono::system_clock::now(),
                                         Entry(std::forward<E>(entry)),
                                         appended++});
        ++channel.appended;
    }

    /// Rule 5: `then` runs once every entry appended until now is handed out (at once where none waits).
    void fence(FenceF then) {
        {
            std::scoped_lock<std::mutex> const lock{m};
            Fence fence{.count = appended, .appended = {}, .then = std::move(then)};
            fence.appended.reserve(channels.size());
            for(auto const& [key, channel] : channels) {
                fence.appended.emplace_back(key, channel.appended);
            }
            fences.push_back(std::move(fence));
            fenceAppended = true;
        }
        cv.notify_one();
    }
};

// Deduction guide helper to extract Entry type from function signature
namespace Detail {
    template<typename F>
    struct FunctionTraits;

    template<typename R, typename T1, typename T2>
    struct FunctionTraits<R(T1, T2)> {
        using entry_type = std::remove_cvref_t<T2>;
    };

    template<typename R, typename T1, typename T2>
    struct FunctionTraits<R (*)(T1, T2)> {
        using entry_type = std::remove_cvref_t<T2>;
    };

    template<typename C, typename R, typename T1, typename T2>
    struct FunctionTraits<R (C::*)(T1, T2) const> {
        using entry_type = std::remove_cvref_t<T2>;
    };

    template<typename C, typename R, typename T1, typename T2>
    struct FunctionTraits<R (C::*)(T1, T2)> {
        using entry_type = std::remove_cvref_t<T2>;
    };

    template<typename Lambda>
    struct FunctionTraits : FunctionTraits<decltype(&Lambda::operator())> {};

    template<typename F>
    using entry_type_t = typename FunctionTraits<F>::entry_type;
}   // namespace Detail

// Deduction guide: deduce Entry from Function's second parameter type
template<typename T,
         typename C,
         typename F,
         typename... Durations>
TimeDelayedQueue(T&&,
                 C&&,
                 F&&,
                 Durations...) -> TimeDelayedQueue<Detail::entry_type_t<std::remove_cvref_t<F>>,
                                                   std::remove_cvref_t<T>,
                                                   std::remove_cvref_t<C>,
                                                   std::remove_cvref_t<F>>;

}   // namespace uc_log::printer
