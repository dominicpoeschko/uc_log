#pragma once
// The blocks of a profile a Kvasir debug probe runs for this client (uc_log/probe/Wire.hpp: ProfileCounts,
// ProfileSamples, ProfileEnded), added up to what the printer hands out (uc_log/printer/Profile.hpp). One run at a
// time: blocks of another run - one this client began before - are left out.
//
// Whoever reads the client's stream channel hands every block here: the RTT source while there is one (ProbeRtt), the
// transport itself otherwise.
#include "uc_log/printer/Profile.hpp"
#include "uc_log/probe/HostWire.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <utility>
#include <variant>

namespace uc_log::probe {

class ProfileSum {
public:
    using W       = HostWire;
    using Profile = uc_log::printer::Profile;

    /// The probe began the run `run` for this client: what was summed before is dropped.
    void begin(std::uint32_t run) {
        run_ = run;
        profile_
          = Profile{.state = Profile::State::running, .byItself = true, .lasted = {}, .cores = {}};
    }

    [[nodiscard]] bool running() const { return profile_.state == Profile::State::running; }

    /// Whoever asked for the run does not look at it any more: nothing more of it is summed, nothing handed out.
    void drop() { profile_ = Profile{}; }

    /// A block of the stream: a profile's is added, any other is not this sum's.
    void take(W::Block const& block) {
        std::visit([this](auto const& body) { add(body); }, block.body);
    }

    /// How the run stands; one that has ended is handed out whole, once.
    Profile taken() {
        if(profile_.state != Profile::State::ended) {
            return Profile{.state = profile_.state, .byItself = true, .lasted = {}, .cores = {}};
        }
        return std::exchange(profile_, Profile{});
    }

private:
    [[nodiscard]] bool mine(std::uint32_t run) const { return running() && run == run_; }

    uc_log::printer::ProfileCore& coreOf(std::uint8_t core) {
        auto const at
          = std::ranges::lower_bound(profile_.cores, core, {}, &uc_log::printer::ProfileCore::core);
        if(at != profile_.cores.end() && at->core == core) { return *at; }
        return *profile_.cores.insert(at, uc_log::printer::ProfileCore{.core = core});
    }

    void add(W::ProfileCounts const& counts) {
        if(!mine(counts.run)) { return; }
        auto& core = coreOf(counts.core);
        for(auto const& entry : counts.counts) { core.count(entry.pc, entry.count); }
    }

    // (how many samples there were, and how many of them without an address, comes with the end)
    void add(W::ProfileSamples const& samples) {
        if(!mine(samples.run)) { return; }
        auto& core = coreOf(samples.core);
        for(auto const pc : samples.pcs) {
            if(pc != uc_log::printer::profileNoAddress) { core.count(pc); }
        }
    }

    void add(W::ProfileEnded const& ended) {
        if(!mine(ended.run)) { return; }
        for(auto const& totals : ended.cores) {
            auto& core   = coreOf(totals.core);
            core.samples = totals.samples;
            core.none    = totals.none;
            // (the probe's, beside what this sum had no room for itself: both are samples in no count)
            core.uncounted += totals.uncounted;
            core.failed = totals.failed;
        }
        profile_.lasted = std::chrono::duration_cast<std::chrono::microseconds>(ended.lasted);
        profile_.state  = Profile::State::ended;
    }

    template<typename Other>
    void add(Other const&) {}

    std::uint32_t run_{};
    Profile       profile_{};
};

}   // namespace uc_log::probe
