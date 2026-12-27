#pragma once

// Where a core spends its time: what sampling its program counter (DWT_PCSR) gave, as the reader hands it to whoever
// asked - the answer of a target_op::ProfilePoll, in bytes. Sampled by a debug probe that does it by itself
// (uc_log/probe/ProfileSum.hpp), or by the reader, read by read, through any other transport (reader/TargetOps.hpp).

#include "uc_log/printer/Le32.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uc_log::printer {

/// DWT_PCSR's value without an address: the core is halted, asleep or has none of an instruction to give.
inline constexpr std::uint32_t profileNoAddress = 0xFFFF'FFFF;

/// Addresses one core's counts hold at most. A megabyte of Thumb code has half as many, and only those that run are
/// sampled: the bound is on what a profile takes of the printer's memory when a target, or a probe, tells of more.
inline constexpr std::size_t profileAddressesMost = std::size_t{1} << 20U;

struct ProfileCore {
    std::uint8_t  core{};
    std::uint64_t samples{};   // reads of the core's sampled program counter
    std::uint64_t none{};      // of them without an address (profileNoAddress)
    /// Of them in no count: a probe's table had no room, or these counts hold profileAddressesMost addresses and
    /// the sample's is not one of them. None while all is right.
    std::uint64_t uncounted{};
    std::uint64_t failed{};   // reads, or bursts of them, the target did not answer
    /// How often each address was sampled, bit 0 (the Thumb bit) left out of the address.
    std::map<std::uint32_t, std::uint64_t> counts{};

    void count(std::uint32_t pc,
               std::uint64_t times = 1) {
        auto const address = pc & ~std::uint32_t{1};
        if(counts.size() < profileAddressesMost) {
            counts[address] += times;
        } else if(auto const known = counts.find(address); known != counts.end()) {
            known->second += times;
        } else {
            uncounted += times;
        }
    }

    /// Samples that stand in a count.
    [[nodiscard]] std::uint64_t counted() const {
        std::uint64_t sum{};
        for(auto const& [pc, n] : counts) { sum += n; }
        return sum;
    }

    bool operator==(ProfileCore const&) const = default;
};

struct Profile {
    enum class State : std::uint8_t {
        none,      // no profile runs, and none has ended that was not handed out
        running,   // `byItself` is told, nothing else yet
        ended      // all of it: handed out with this, once
    };

    State state{State::none};
    /// The transport samples by itself, between its other work: a poll only looks how it stands. False: every poll
    /// is a burst of reads, and the next one is worth asking for at once.
    bool                      byItself{};
    std::chrono::microseconds lasted{};
    std::vector<ProfileCore>  cores{};   // lowest core first
    bool                      operator==(Profile const&) const = default;
};

namespace Detail {
    inline void appendLe64(std::vector<std::byte>& out,
                           std::uint64_t           value) {
        appendLe32(out, static_cast<std::uint32_t>(value));
        appendLe32(out, static_cast<std::uint32_t>(value >> 32U));
    }

    // Takes words from the front of bytes; `ok` goes false, and stays, once they run out.
    struct LeReader {
        std::span<std::byte const> bytes;
        bool                       ok{true};

        std::uint32_t u32() {
            if(bytes.size() < 4) {
                ok    = false;
                bytes = {};
                return 0;
            }
            auto const v = le32(bytes);
            bytes        = bytes.subspan(4);
            return v;
        }

        std::uint64_t u64() {
            auto const low = u32();
            return low | (std::uint64_t{u32()} << 32U);
        }
    };
}   // namespace Detail

/// A profile as a target op's answer.
inline std::vector<std::byte> profileBytes(Profile const& profile) {
    std::vector<std::byte> out;
    appendLe32(out, static_cast<std::uint32_t>(profile.state));
    appendLe32(out, profile.byItself ? 1U : 0U);
    if(profile.state != Profile::State::ended) { return out; }
    Detail::appendLe64(out, static_cast<std::uint64_t>(profile.lasted.count()));
    appendLe32(out, static_cast<std::uint32_t>(profile.cores.size()));
    for(auto const& core : profile.cores) {
        appendLe32(out, core.core);
        Detail::appendLe64(out, core.samples);
        Detail::appendLe64(out, core.none);
        Detail::appendLe64(out, core.uncounted);
        Detail::appendLe64(out, core.failed);
        appendLe32(out, static_cast<std::uint32_t>(core.counts.size()));
        for(auto const& [pc, n] : core.counts) {
            appendLe32(out, pc);
            Detail::appendLe64(out, n);
        }
    }
    return out;
}

/// nullopt: `bytes` are no profile's (profileBytes).
inline std::optional<Profile> profileOf(std::span<std::byte const> bytes) {
    Detail::LeReader in{.bytes = bytes};
    Profile          profile{};
    auto const       state = in.u32();
    if(!in.ok || state > static_cast<std::uint32_t>(Profile::State::ended)) { return std::nullopt; }
    profile.state    = static_cast<Profile::State>(state);
    profile.byItself = in.u32() != 0;
    if(profile.state == Profile::State::ended) {
        profile.lasted   = std::chrono::microseconds{static_cast<std::int64_t>(in.u64())};
        auto const cores = in.u32();
        for(std::uint32_t c = 0; c != cores && in.ok; ++c) {
            ProfileCore core{};
            core.core          = static_cast<std::uint8_t>(in.u32());
            core.samples       = in.u64();
            core.none          = in.u64();
            core.uncounted     = in.u64();
            core.failed        = in.u64();
            auto const entries = in.u32();
            for(std::uint32_t e = 0; e != entries && in.ok; ++e) {
                auto const pc = in.u32();
                core.counts.emplace_hint(core.counts.end(), pc, in.u64());
            }
            profile.cores.push_back(std::move(core));
        }
    }
    if(!in.ok || !in.bytes.empty()) { return std::nullopt; }
    return profile;
}

/// The longest profile one start asks for: the control socket's `sample` and the window's profile page.
inline constexpr std::chrono::milliseconds profileLongest{600'000};
/// How long the window's profile page samples until told otherwise: kvasir_bench.py profile's default.
inline constexpr std::chrono::milliseconds profileTimeFirst{10'000};
/// How often a profile that runs by itself is looked at.
inline constexpr std::chrono::milliseconds profilePollEvery{20};
/// How long a profile may take to end, behind its time or behind its stop, before its starter gives up on it.
inline constexpr std::chrono::milliseconds profileEndGrace{3000};
/// What its starter says when it gave up on a profile (ProfileFollow::Step::givenUp).
inline constexpr std::string_view profileNotEnded{"the profile did not end"};

/// A profile as its starter follows it after the start (the control socket's `sample`, the window's profile page):
/// polled until it has ended; stopped when the starter wants it to end early or when it outlives its time by
/// profileEndGrace; given up when it has not ended profileEndGrace after its stop. Times count from the start, on
/// the starter's clock.
class ProfileFollow {
public:
    enum class Step : std::uint8_t {
        poll,     // look again
        stop,     // send a ProfileStop now, then look again
        givenUp   // it did not end behind its stop: profileNotEnded
    };

    explicit ProfileFollow(std::chrono::milliseconds duration) : duration_{duration} {}

    /// After a poll that found the profile running, `elapsed` after its start; `ending`: its starter wants it ended.
    Step running(std::chrono::microseconds elapsed,
                 bool                      ending) {
        if(!stoppedAt_) {
            if(ending || elapsed > duration_ + profileEndGrace) {
                stoppedAt_ = elapsed;
                return Step::stop;
            }
            return Step::poll;
        }
        return elapsed - *stoppedAt_ > profileEndGrace ? Step::givenUp : Step::poll;
    }

    /// A ProfileStop went out.
    [[nodiscard]] bool stopped() const { return stoppedAt_.has_value(); }

private:
    std::chrono::milliseconds                duration_;
    std::optional<std::chrono::microseconds> stoppedAt_{};
};

/// A ProfilePoll's answer (the op's bytes) as a profile that runs or has ended, or why it is none: bytes that are no
/// profile's, or no profile there any more - it ended with the connection it ran on.
inline std::expected<Profile,
                     std::string>
polledProfile(std::span<std::vector<std::byte> const> answer) {
    auto const profile = answer.empty() ? std::nullopt : profileOf(answer.front());
    if(!profile) {
        return std::unexpected{std::string{"the transport answered what is no profile"}};
    }
    if(profile->state == Profile::State::none) {
        return std::unexpected{
          std::string{"the profile ended with the connection it ran on (the target's session "
                      "ended: a reset?)"}};
    }
    return *profile;
}

}   // namespace uc_log::printer
