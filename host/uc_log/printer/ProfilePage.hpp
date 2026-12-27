#pragma once

// The window's profile page, for any front end: what the next profile samples (its time and its cores, each asked in a
// dialog), the one running (its progress; Cancel ends it), and the last one that ended as kvasir_bench.py profile
// prints it - the totals line, then the functions of the map by their samples with each one's share and the shares
// added up, for each core and for all of them together. Rows from the inspector's Snapshot (its ProfileRun, ranked by
// ProfileRank.hpp); `now` is the caller's: no clock is read here.

#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/InspectorText.hpp"
#include "uc_log/printer/PageForm.hpp"
#include "uc_log/printer/PanelRows.hpp"
#include "uc_log/printer/PrinterPages.hpp"
#include "uc_log/printer/Profile.hpp"
#include "uc_log/printer/ProfileRank.hpp"
#include "uc_log/printer/TargetInspector.hpp"
#include "uc_log/printer/TargetOp.hpp"
#include "uc_log/printer/Tone.hpp"
#include "uc_log/printer/WindowActions.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fmt/format.h>
#include <mp-units/framework.h>
#include <mp-units/systems/si/prefixes.h>
#include <mp-units/systems/si/units.h>
#include <string>
#include <utility>
#include <vector>

namespace uc_log::printer {

/// What the profile page chose: what the next start samples (first: profileTimeFirst of the core the printer is
/// attached to, what every transport can), which of the result's views is shown, and the table's first row shown.
struct ProfileChoice {
    target_op::ProfileStart request{.cores = 0, .duration = profileTimeFirst};
    std::size_t             view{};
    std::size_t             top{};
};

/// The cells of a table row before the function's name.
inline constexpr std::size_t profileNumberCells = 29;

/// The room a window gives the page's table: its rows of functions, and the cells a function's name takes.
struct ProfileRoom {
    std::size_t rows{20};
    std::size_t nameCells{60};
};

/// Samples a second.
using SampleRate = mp_units::quantity<mp_units::si::hertz, double>;

/// `counted` samples over `lasted`; none for no time.
inline SampleRate sampleRate(std::uint64_t             counted,
                             std::chrono::microseconds lasted) {
    using namespace mp_units;
    if(lasted.count() <= 0) { return 0.0 * si::hertz; }
    auto const time = static_cast<double>(lasted.count()) * si::micro<si::second>;
    return (static_cast<double>(counted) / time).in(si::hertz);
}

/// A count with its thousands set apart, as kvasir_bench.py prints a rate: 50,000.
inline std::string groupedNumber(std::uint64_t n) {
    auto        digits = std::to_string(n);
    std::string out;
    for(std::size_t i = 0; i != digits.size(); ++i) {
        if(i != 0 && (digits.size() - i) % 3 == 0) { out += ','; }
        out += digits[i];
    }
    return out;
}

/// "10 s", "0.25 s", "1.31008 s": seconds as kvasir_bench.py profile writes them (profiling.py sampled_line, Python's
/// `:g`: six significant digits, no trailing zeros; a profile cancelled lasts to the microsecond).
inline std::string profileTime(std::chrono::duration<double> time) {
    return fmt::format("{:.6g} s", time.count());
}

/// A ProfileStart's cores in words: none named is the core the printer is attached to.
inline std::string profileCores(std::uint8_t cores) {
    if(cores == 0) { return "the attached core"; }
    std::vector<unsigned> named;
    for(unsigned c = 0; c != 8; ++c) {
        if((cores & (1U << c)) != 0) { named.push_back(c); }
    }
    if(named.size() == 1) { return fmt::format("core {}", named.front()); }
    std::string out{"cores "};
    for(std::size_t i = 0; i != named.size(); ++i) {
        out += fmt::format("{}{}", i == 0 ? "" : i + 1 == named.size() ? " and " : ", ", named[i]);
    }
    return out;
}

/// A view's name: its core, or all of them.
inline std::string profileViewName(ProfileView const& view) {
    return view.core ? fmt::format("core {}", *view.core) : std::string{"all cores"};
}

/// kvasir_bench.py profile's first line for a view (profiling.py sampled_line): its words and number format except
/// for two clauses. It holds the samples in the ranking, over how long, at which rate, then what is not ranked -
/// without an address, in no count, unanswered reads, outside every function. That last clause names where the
/// functions come from, which differs: the command line ranks by the ELF ("outside the ELF's code"), the page by the
/// linker map. sampled_line's clause for addresses an answer left out has no counterpart: the page gets a profile's
/// every count.
inline std::string profileTotals(ProfileView const&        view,
                                 std::chrono::microseconds lasted) {
    auto const seconds = std::chrono::duration<double>(lasted);
    auto const rate    = sampleRate(view.counted, lasted);
    auto       line    = fmt::format("{} samples over {}", view.counted, profileTime(seconds));
    if(lasted.count() > 0) {
        line += fmt::format(" ({}/s)",
                            groupedNumber(static_cast<std::uint64_t>(
                              std::llround(rate.numerical_value_in(mp_units::si::hertz)))));
    }
    if(view.none != 0) { line += fmt::format(", {} without a PC (0xFFFFFFFF)", view.none); }
    if(view.uncounted != 0) {
        line += fmt::format(", {} the probe or the printer had no room to count", view.uncounted);
    }
    if(view.failed != 0) {
        line += fmt::format(", {} reads the target did not answer", view.failed);
    }
    if(view.outside != 0) { line += fmt::format(", {} outside the map's functions", view.outside); }
    return line;
}

/// A row of the table: a function's samples, its share of the ranked ones and the shares down to it together (both
/// fractions of 1).
struct ProfileRow {
    std::string   name;   // empty: outside every function of the map
    std::uint64_t samples{};
    double        share{};
    double        cumulative{};
};

inline std::vector<ProfileRow> profileRows(ProfileView const& view) {
    std::vector<ProfileRow> out;
    out.reserve(view.functions.size());
    auto const    total = static_cast<double>(std::max<std::uint64_t>(view.counted, 1));
    std::uint64_t sum{};
    for(auto const& f : view.functions) {
        sum += f.samples;
        out.push_back({f.name,
                       f.samples,
                       static_cast<double>(f.samples) / total,
                       static_cast<double>(sum) / total});
    }
    return out;
}

namespace Detail {
    // `text` as a row of its words: a narrow window wraps it between them, where one part would be cut off
    inline PanelRow wrapping(Tone             tone,
                             std::string_view text) {
        PanelRow    row;
        std::size_t at = 0;
        while(at < text.size()) {
            auto const space = text.find(' ', at);
            auto const end   = space == std::string_view::npos ? text.size() : space + 1;
            row.push_back(toned(tone, std::string{text.substr(at, end - at)}));
            at = end;
        }
        return row;
    }

    inline constexpr std::string_view profileOutsideName{"?? in no function of the map"};

    inline std::string profileRowNumbers(std::string_view samples,
                                         std::string_view share,
                                         std::string_view cumulative) {
        return fmt::format("{:>11} {:>7} {:>7}  ", samples, share, cumulative);
    }

    // the characters of UTF-8 `text`, the cells it takes: a symbol's name is ASCII and the "…" shortName puts in,
    // each one cell wide
    inline std::size_t profileCells(std::string_view text) {
        return static_cast<std::size_t>(std::ranges::count_if(text, [](char c) {
            return (static_cast<unsigned char>(c) & 0xC0U) != 0x80U;
        }));
    }

    // a function's name in `cells`: shortened as the other pages do (shortName), then - still longer - its last
    // cells - 1 characters kept behind a "…" (two functions differ there)
    inline std::string profileName(std::string_view name,
                                   std::size_t      cells) {
        auto out = shortName(name, cells);
        if(profileCells(out) <= cells || cells < 2) { return out; }
        // back from the end to the start of the (cells - 1)th character, never into the middle of one
        auto        from = out.size();
        std::size_t kept = 0;
        while(from != 0 && kept != cells - 1) {
            --from;
            if((static_cast<unsigned char>(out[from]) & 0xC0U) != 0x80U) { ++kept; }
        }
        return "…" + out.substr(from);
    }

    inline void profileStatus(Page&                                        p,
                              TargetInspector::Snapshot::ProfileRun const& run,
                              Clock::time_point                            now) {
        auto& box = p.box("⏱ Profile", true);
        box.push_back({label("PC samples (DWT_PCSR) by function of the map")});
        if(run.running) {
            auto const  time    = std::chrono::duration<double>(run.request.duration);
            auto const  elapsed = std::min(std::chrono::duration<double>(now - run.started), time);
            auto const  ratio   = time.count() > 0 ? elapsed / time : 1.0;
            std::string state;
            if(run.stopping) {
                state = "● stopping: what it sampled comes";
            } else if(ratio >= 1.0) {
                state = fmt::format("● {} sampled: its end comes", profileTime(time));
            } else {
                state = fmt::format("● sampling {} for {}:",
                                    profileCores(run.request.cores),
                                    profileTime(time));
            }
            box.push_back({toned(Tone::ok, state + " "),
                           toned(Tone::info, gaugeText(ratio, 20)),
                           label(fmt::format(" {:.1f} of {}{}",
                                             elapsed.count(),
                                             profileTime(time),
                                             run.byItself ? " · by the probe itself" : ""))});
            return;
        }
        if(!run.error.empty()) {
            box.push_back(wrapping(Tone::bad, "✘ " + run.error));
            return;
        }
        if(!run.result) {
            box.push_back({label("no profile yet: ▶ Start samples what is chosen above")});
            return;
        }
        auto const asked = std::chrono::duration<double>(run.resultRequest.duration);
        box.push_back(
          {toned(Tone::plain,
                 run.endedEarly
                   ? fmt::format("○ ended: {}, {} asked, stopped after {}",
                                 profileCores(run.resultRequest.cores),
                                 profileTime(asked),
                                 profileTime(std::chrono::duration<double>(run.result->lasted)))
                   : fmt::format("○ ended: {}, {} · {}",
                                 profileCores(run.resultRequest.cores),
                                 profileTime(asked),
                                 run.result->byItself ? "by the probe itself" : "read by read"))});
    }
}   // namespace Detail

/// The profile page: its tools (Start, or Cancel while one runs; Clear), what to sample, the running profile or the
/// last result. `choice.view` and `choice.top` are taken as they are (the caller keeps them within the result).
inline Page profileForm(TargetInspector::Snapshot const& s,
                        ProfileChoice const&             choice,
                        Clock::time_point                now,
                        ProfileRoom                      room) {
    using namespace Detail;
    Page        p;
    auto const& run = s.profile;
    if(run.running) {
        p.tool("■ Cancel", WindowAction{action::StopProfile{}}, ButtonLook::danger);
    } else {
        p.tool("▶ Start", WindowAction{action::StartProfile{choice.request}}, ButtonLook::go);
        if(run.result || !run.error.empty()) {
            p.tool("🗑 Clear", WindowAction{action::ClearProfile{}});
        }
    }
    auto& what = p.box("⚙ What to sample", true);
    what.push_back(
      {p.button(
         fmt::format("✎ {} …", profileTime(std::chrono::duration<double>(choice.request.duration))),
         WindowAction{action::Edit{Field::profileDuration}}),
       label(" of "),
       p.button(fmt::format("✎ {} …", profileCores(choice.request.cores)),
                WindowAction{action::Edit{Field::profileCores}})});
    profileStatus(p, run, now);
    if(run.running || !run.result) { return p; }

    auto const& views = run.result->views;
    if(views.empty()) {
        p.box("📊 Totals", true).push_back({label("no core in the profile: no samples")});
        return p;
    }
    auto const  at     = std::min(choice.view, views.size() - 1);
    auto const& view   = views[at];
    auto&       totals = p.box(views.size() > 1 ? fmt::format("📊 {}", profileViewName(view))
                                                : std::string{"📊 Totals"},
                               true);
    if(views.size() > 1) {
        PanelRow pick;
        for(std::size_t i = 0; i != views.size(); ++i) {
            pick.push_back(
              p.option(profileViewName(views[i]), i == at, WindowAction{action::ProfileView{i}}));
        }
        totals.push_back(std::move(pick));
    }
    totals.push_back(wrapping(Tone::plain, profileTotals(view, run.result->lasted)));
    if(view.onlyZero) {
        // an unimplemented DWT_PCSR is RAZ/WI: DDI0419E (Armv6-M ARM) C1.7.2, DDI0403E (Armv7-M ARM) C1.8.5
        totals.push_back(wrapping(Tone::bad, "DWT_PCSR reads 0: this core has no DWT_PCSR"));
    } else if(view.counted == 0 && view.none != 0) {
        // 0xFFFFFFFF: Debug state, Secure state without SecureNoninvasiveDebugAllowed, DEMCR.TRCENA 0 (DDI0553B
        // Armv8-M ARM rule RYPHZ; DDI0419E C1.7.2: Debug state, non-invasive debug not permitted)
        totals.push_back(
          wrapping(Tone::warn,
                   "every sample read 0xFFFFFFFF: the core is halted, runs Secure code without "
                   "Secure debug, or DEMCR.TRCENA is 0"));
    } else if(view.samples == 0) {
        totals.push_back({toned(Tone::warn, "no samples")});
    }
    auto const rows = profileRows(view);
    if(rows.empty()) { return p; }

    auto const shown  = std::min(rows.size(), std::max<std::size_t>(room.rows, 1));
    auto const top    = std::min(choice.top, rows.size() - shown);
    auto       legend = fmt::format("🔥 {} function{}", rows.size(), rows.size() == 1 ? "" : "s");
    if(shown < rows.size()) {
        legend += fmt::format(" · rows {}-{} of {}", top + 1, top + shown, rows.size());
    }
    auto& table = p.box(std::move(legend), true);
    table.push_back(
      {toned(Tone::warn, profileRowNumbers("samples", "share", "cum.") + "function")});
    for(std::size_t i = top; i != top + shown; ++i) {
        auto const& r = rows[i];
        table.push_back({
          label(profileRowNumbers(groupedNumber(r.samples),
                                  fmt::format("{:.1f} %", 100.0 * r.share),
                                  fmt::format("{:.1f} %", 100.0 * r.cumulative))),
          r.name.empty()
            ? label(std::string{profileOutsideName}
             )
            : PanelPart{RunKind::function, 0, {}, profileName(r.name, room.nameCells)}
        });
    }
    if(shown < rows.size()) { p.scrolling({1, top, rows.size()}); }   // under the heading
    return p;
}

}   // namespace uc_log::printer
