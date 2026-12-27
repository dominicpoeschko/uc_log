#pragma once
// What a Kvasir debug probe did by itself to a target whose bus was stuck (uc_log/probe/Wire.hpp: Freeing, FreeStep),
// as a printer learns it. The probe's last freeing rides on every Welcome, so the printer hears of it at its next
// connection whether it had a stream or not - and while its attaches fail it has none, and connects again every
// second. The printer keeps across its connections which freeing of which run of which probe it has said: a new one
// is said once, and one that reset the chip names what the next boot finds - a count of boots that logged that was
// not kept is the probe's freeing then, not a download or a watchdog (printer/reader/BootCount.hpp).
//
// With it what the probe says of itself (StatusText.hpp, SelfNews): why it started again, and what goes wrong in it.
#include "uc_log/detail/Lifetimebound.hpp"
#include "uc_log/probe/HostWire.hpp"
#include "uc_log/probe/StatusText.hpp"

#include <chrono>
#include <cstdint>
#include <fmt/format.h>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uc_log::probe {

class Freeings {
public:
    using W = HostWire;

    /// One thing to say: an error (a freeing since this printer's last look), or a status (one from before it);
    /// `cause`: the probe reset the chip - what the next look at the boot count names the RAM's loss by.
    struct News {
        std::string                text;
        bool                       error{};
        std::optional<std::string> cause;
    };

    /// The Welcome of a new connection: a run of the probe, and a freeing it carries, that were not said yet are news.
    void welcome(W::Welcome const& welcome) {
        if(auto line = self_.welcome(welcome)) {
            news_.push_back(
              News{.text = std::move(line->text), .error = line->error, .cause = std::nullopt});
        }
        bool const          sameProbe = seen_ && seen_->serial == welcome.serial;
        bool const          sameRun   = sameProbe && seen_->run == welcome.run;
        std::uint32_t const before    = sameRun ? seen_->number : 0U;
        auto const&         freed     = welcome.freed;
        seen_                         = Seen{.serial = welcome.serial,
                                             .run    = welcome.run,
                                             .number = freed ? freed->number : before};
        if(!freed || freed->number == before) { return; }
        auto const ago = std::chrono::duration_cast<std::chrono::milliseconds>(
          welcome.uptime >= freed->at ? welcome.uptime - freed->at : ProbeTime{});
        if(!sameProbe) {
            // before this printer looked at this probe: history, and no cause of anything it will find (the boot
            // it meets may be any number of boots later)
            news_.push_back(
              News{.text  = fmt::format("the probe {} {} before this printer connected",
                                        what(freed->step),
                                        seconds(ago)),
                   .error = false,
                   .cause = std::nullopt});
            return;
        }
        auto const missed = freed->number - before;
        news_.push_back(
          News{.text = fmt::format(
                 "⚠ the probe {} {} ago{}",
                 what(freed->step),
                 seconds(ago),
                 missed > 1 ? fmt::format(" ({} freeings since this printer's last look)", missed)
                            : std::string{}),
               .error = true,
               .cause = causeOf(freed->step)});
    }

    /// What the probe says of its own health, kept from one connection to the next.
    [[nodiscard]] SelfNews& self() UC_LOG_LIFETIMEBOUND { return self_; }

    /// What was not said yet, oldest first; gone from here afterwards.
    [[nodiscard]] std::vector<News> take() { return std::exchange(news_, {}); }

    /// What the next boot's lost count is named by, after a freeing that reset the chip.
    static std::optional<std::string> causeOf(FreeStep step) {
        switch(step) {
        case FreeStep::debugReset:
            return "the probe reset the chip to free its stuck bus (a debug reset)";
        case FreeStep::resetLine:
            return "the probe reset the chip to free its stuck bus (its reset line)";
        case FreeStep::notFreed:
        case FreeStep::leftAlone: return std::nullopt;
        }
        return std::nullopt;
    }

private:
    struct Seen {
        std::uint32_t serial{};
        std::uint32_t run{};
        std::uint32_t number{};   // the last freeing of that run said (0: none)
    };

    static std::string_view what(FreeStep step) {
        switch(step) {
        case FreeStep::debugReset:
            return "freed the target's stuck bus by a debug reset (CDBGRSTREQ: the chip reset)";
        case FreeStep::resetLine:
            return "freed the target's stuck bus by its reset line (the debug reset did not: the "
                   "chip reset)";
        case FreeStep::notFreed:
            return "found the target's bus stuck and could not free it (neither a debug reset nor "
                   "its reset "
                   "line): it tries again";
        case FreeStep::leftAlone:
            return "found the target's bus stuck and left it as it is, as it was told to "
                   "(--leave_stuck, "
                   "or the probe's own setting): only a reset frees it";
        }
        return "did something unknown to a stuck target";
    }

    static std::string seconds(std::chrono::milliseconds t) {
        return fmt::format("{}.{:03} s", t.count() / 1000, t.count() % 1000);
    }

    std::optional<Seen> seen_;
    std::vector<News>   news_;
    SelfNews            self_;
};

}   // namespace uc_log::probe
