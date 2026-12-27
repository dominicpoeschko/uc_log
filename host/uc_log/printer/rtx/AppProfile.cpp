// The App: the profile page (printer/ProfilePage.hpp) - what the next profile samples, the one running, the last
// result's table of functions sized to the page, its rows scrolling by themselves (the wheel, its scrollbar, the
// keys) - and its keys: ←→ the result's core, ↑↓ PgUp PgDn the table.

#include "uc_log/printer/rtx/App.hpp"

#include "uc_log/printer/ProfilePage.hpp"

#include <algorithm>
#include <cstddef>
#include <fmt/format.h>
#include <string>

namespace uc_log::printer::rtx {

namespace {
    // the rows a page's boxes take above the table, besides their own: a frame's two borders each
    constexpr std::size_t frameRows = 2;
    // the cells beside a table row: the box's frame and padding, the scrollbar
    constexpr std::size_t besideCells = 5;
    // the fewest a function's name gets, however narrow the window
    constexpr std::size_t nameCellsLeast = 10;
}   // namespace

std::string App::profileWhat() const {
    if(!inspection) { return {}; }
    auto const& run = inspection->profile;
    if(run.running) { return run.stopping ? "stopping" : "sampling"; }
    if(!run.error.empty()) { return "failed"; }
    if(!run.result || run.result->views.empty()) { return {}; }
    auto const& views  = run.result->views;
    auto const& chosen = views[std::min(pages_.profileView, views.size() - 1)];
    return fmt::format("{} function{}",
                       chosen.functions.size(),
                       chosen.functions.size() == 1 ? "" : "s");
}

Page App::profilePage() {
    if(!inspection) {
        Page none;
        none.box("🔥 Profile").push_back({label("no inspector: this window reads no target")});
        return none;
    }
    auto const& run    = inspection->profile;
    auto const  views  = run.result ? run.result->views.size() : 0;
    pages_.profileView = views == 0 ? 0 : std::min(pages_.profileView, views - 1);
    // the table's rows: the page's (its head off) less what to sample (a frame, two rows), the state (a frame, two
    // rows), the totals (a frame, the views, the line, a note) and the table's frame and heading
    std::size_t functions = 0;
    std::size_t totals    = 2;
    if(run.result && views != 0) {
        functions = run.result->views[pages_.profileView].functions.size();
        totals += views > 1 ? 1 : 0;
    }
    auto const pageRows = panelRows() > 1 ? panelRows() - 1 : 1;
    auto const above   = (frameRows + 2) + (frameRows + 2) + (frameRows + totals) + (frameRows + 1);
    auto const room    = pageRows > above + 3 ? pageRows - above : 3;
    auto const shown   = std::min(functions, room);
    pages_.profileTop  = std::min(pages_.profileTop, functions > shown ? functions - shown : 0);
    pages_.profileRows = shown;
    auto const cells   = static_cast<std::size_t>(std::max(width_, 1));
    auto const name    = std::max(
      cells > profileNumberCells + besideCells ? cells - profileNumberCells - besideCells : 0,
      nameCellsLeast);
    return profileForm(*inspection,
                       ProfileChoice{.request = pages_.profileRequest,
                                     .view    = pages_.profileView,
                                     .top     = pages_.profileTop},
                       Clock::now(),
                       ProfileRoom{.rows = std::max<std::size_t>(shown, 1), .nameCells = name});
}

void App::scrollProfile(long rows) {
    // the next fill keeps the first row shown within the table
    auto const top    = static_cast<long>(pages_.profileTop) + rows;
    pages_.profileTop = static_cast<std::size_t>(std::max(top, 0L));
    relayout();
}

bool App::profileKey(::rtxui::Event::Keyboard const& k) {
    using Keyboard     = ::rtxui::Event::Keyboard;
    auto const special = k.special();
    auto const step    = static_cast<long>(std::max<std::size_t>(pages_.profileRows, 1));
    if(special == Keyboard::ArrowUp || special == Keyboard::ArrowDown || special == Keyboard::PageUp
       || special == Keyboard::PageDown)
    {
        scrollProfile(special == Keyboard::ArrowUp     ? -1
                      : special == Keyboard::ArrowDown ? 1
                      : special == Keyboard::PageUp    ? -step
                                                       : step);
        return true;
    }
    if(special != Keyboard::ArrowLeft && special != Keyboard::ArrowRight) { return false; }
    // the result's views, as the metrics' ranges
    auto const views
      = inspection && inspection->profile.result ? inspection->profile.result->views.size() : 0;
    if(views > 1) {
        pages_.profileView = special == Keyboard::ArrowLeft
                             ? (pages_.profileView + views - 1) % views
                             : (pages_.profileView + 1) % views;
        pages_.profileTop  = 0;
    }
    relayout();
    return true;
}

}   // namespace uc_log::printer::rtx
