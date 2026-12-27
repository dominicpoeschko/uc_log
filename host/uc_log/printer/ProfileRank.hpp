#pragma once

// A profile ranked by function, for any front end: an ended profile's counts (Profile.hpp) put to the functions of the
// linker map they lie in (MapSymbols::containing, the symbols every page of the inspector names) - for each core, and
// for all of them together when there are more - with the totals kvasir_bench.py profile prints in its first line.

#include "uc_log/printer/MapSymbols.hpp"
#include "uc_log/printer/Profile.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace uc_log::printer {

/// The samples of one function of the map, or (an empty name) of every address in none.
struct ProfileFunction {
    std::string   name;
    std::uint32_t address{};   // its start; 0: outside every function
    std::uint64_t samples{};

    bool operator==(ProfileFunction const&) const = default;
};

/// One core's profile, or all cores' together, ranked: `samples` is `none`, `uncounted` and `counted` together, and
/// `counted` is the functions' samples together.
struct ProfileView {
    std::optional<std::uint8_t> core;   // none: every core of the profile together
    std::uint64_t               samples{};
    // without an address, DWT_PCSR 0xFFFFFFFF: halted, Secure code without Secure debug, no recent instruction
    // address (DDI0553B Armv8-M ARM rule RYPHZ, DDI0419E Armv6-M ARM C1.7.2)
    std::uint64_t none{};
    std::uint64_t uncounted{};   // in no count: a probe's or the printer's table was full
    std::uint64_t counted{};
    std::uint64_t failed{};    // reads, or bursts of them, the target did not answer
    std::uint64_t outside{};   // counted at addresses in no function of the map
    // every counted sample read 0: the core has no DWT_PCSR, whose place is then RAZ/WI (DDI0419E C1.7.2,
    // DDI0403E Armv7-M ARM C1.8.5)
    bool onlyZero{};
    /// The most sampled first, equal ones by address; the samples outside every function as one row of their own.
    std::vector<ProfileFunction> functions;

    bool operator==(ProfileView const&) const = default;
};

struct RankedProfile {
    std::chrono::microseconds lasted{};
    bool                      byItself{};   // sampled by the probe itself, not read by read
    /// One per core, lowest first; with more than one core, all of them together in front.
    std::vector<ProfileView> views;

    bool operator==(RankedProfile const&) const = default;
};

namespace Detail {
    inline ProfileView rankCounts(std::optional<std::uint8_t>    core,
                                  std::map<std::uint32_t,
                                           std::uint64_t> const& counts,
                                  MapSymbols const&              symbols) {
        ProfileView view;
        view.core = core;
        // by the function's start: one row per function, in address order before the sort by samples (equal ones
        // stay in that order)
        std::map<std::uint32_t, ProfileFunction> byStart;
        view.onlyZero = !counts.empty();
        for(auto const& [pc, n] : counts) {
            view.counted += n;
            if(pc != 0) { view.onlyZero = false; }
            if(auto const* s = symbols.containing(pc)) {
                auto& row = byStart[s->start()];
                if(row.name.empty()) {
                    row.name    = s->name;
                    row.address = s->start();
                }
                row.samples += n;
            } else {
                view.outside += n;
            }
        }
        for(auto& [start, row] : byStart) { view.functions.push_back(std::move(row)); }
        if(view.outside != 0) {
            ProfileFunction none;
            none.samples = view.outside;
            view.functions.push_back(std::move(none));
        }
        std::ranges::stable_sort(view.functions, std::greater{}, &ProfileFunction::samples);
        return view;
    }
}   // namespace Detail

/// `profile` (ended) by function of `symbols`.
inline RankedProfile rankProfile(Profile const&    profile,
                                 MapSymbols const& symbols) {
    RankedProfile out{.lasted = profile.lasted, .byItself = profile.byItself, .views = {}};
    std::map<std::uint32_t, std::uint64_t> all;
    ProfileView                            together{};
    for(auto const& core : profile.cores) {
        auto view      = Detail::rankCounts(core.core, core.counts, symbols);
        view.samples   = core.samples;
        view.none      = core.none;
        view.uncounted = core.uncounted;
        view.failed    = core.failed;
        out.views.push_back(std::move(view));
        for(auto const& [pc, n] : core.counts) { all[pc] += n; }
        together.samples += core.samples;
        together.none += core.none;
        together.uncounted += core.uncounted;
        together.failed += core.failed;
    }
    if(profile.cores.size() > 1) {
        auto view      = Detail::rankCounts(std::nullopt, all, symbols);
        view.samples   = together.samples;
        view.none      = together.none;
        view.uncounted = together.uncounted;
        view.failed    = together.failed;
        out.views.insert(out.views.begin(), std::move(view));
    }
    return out;
}

}   // namespace uc_log::printer
