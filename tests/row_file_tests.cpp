// printer/RowFile.hpp: a log file's rows written with write(2) - short writes continued, a failed write said once with
// errno and the rows lost counted, no row glued to one a failure cut, and the recovery said.
#include "support/Check.hpp"
#include "uc_log/printer/RowFile.hpp"

#include <cerrno>
#include <cstdio>
#include <fmt/format.h>
#include <string>
#include <string_view>
#include <vector>

namespace {

// the disk: what write() put there; `room` bytes fit (then `error`), each write takes at most `chunk` bytes
struct Disk {
    std::string data;
    std::size_t room  = static_cast<std::size_t>(-1);
    std::size_t chunk = static_cast<std::size_t>(-1);
    int         error = EDQUOT;

    uc_log::printer::RowFile::WriteF writer() UC_LOG_LIFETIMEBOUND {
        return [this](int, void const* p, std::size_t n) -> ssize_t {
            if(room == 0) {
                errno = error;
                return -1;
            }
            auto const take = std::min({n, chunk, room});
            data.append(static_cast<char const*>(p), take);
            room -= take;
            return static_cast<ssize_t>(take);
        };
    }
};

std::vector<std::string> lines(std::string const& text) {
    std::vector<std::string> out;
    std::size_t              at = 0;
    while(at < text.size()) {
        auto const nl = text.find('\n', at);
        out.push_back(text.substr(at, nl - at));
        at = nl == std::string::npos ? text.size() : nl + 1;
    }
    return out;
}

void cases() {
    {   // short writes: every row whole
        Disk d;
        d.chunk = 7;
        uc_log::printer::RowFile f{d.writer()};
        f.attach(99, "t.rttlog");
        f.row("row one");
        f.row("row two, a little longer\n");
        CHECK(!f.flush(), "short writes: nothing to say");
        CHECK(d.data == "row one\nrow two, a little longer\n",
              "short writes: both rows whole, in order");
    }
    {   // the quota is hit in the middle of a row, then space comes back
        Disk d;
        d.room = 12;   // "row one\n" (8) and 4 bytes of the next
        uc_log::printer::RowFile f{d.writer()};
        f.attach(99, "t.rttlog");
        f.row("row one");
        f.row("row two");
        f.row("row three");
        auto const said = f.flush();
        CHECK(said && said->contains("errno 122") && said->contains("2 rows lost"),
              "quota: said with errno, the broken row and the one after it counted");
        if(said) { std::printf("  %s\n", said->c_str()); }
        CHECK(!f.allWritten(), "not every row is in the file");
        f.row("row four");
        CHECK(!f.flush() && f.lostRows() == 3, "still failing: said only once, counted on");
        CHECK(!f.allWritten(), "a failed write that says nothing has not written its rows either");
        d.room = static_cast<std::size_t>(-1);
        f.row("row five");
        auto const again = f.flush();
        CHECK(again && again->contains("again: 3 rows lost"),
              "space again: said with the rows lost");
        CHECK(f.allWritten(), "and what is given from then on is written");
        auto const l = lines(d.data);
        CHECK(l.size() == 3 && l[0] == "row one" && l[1] == "row " && l[2] == "row five",
              "the next row starts on a new line, never glued to the half row");
    }
    {   // ENOSPC as well, and a failure before anything of a batch went out
        Disk d;
        d.room  = 0;
        d.error = ENOSPC;
        uc_log::printer::RowFile f{d.writer()};
        f.attach(99, "t.status.log");
        f.row("a");
        auto const said = f.flush();
        CHECK(said && said->contains("errno 28") && said->contains("1 row lost"),
              "disk full: said");
        d.room = static_cast<std::size_t>(-1);
        f.row("b");
        CHECK(f.flush().has_value() && d.data == "b\n", "nothing half written: no extra newline");
    }
}

// keepWhileFailing: the rows a failed write could not take wait for the next one, which goes on where it broke off;
// past keptLimit they are dropped as without it.
void kept() {
    {
        Disk d;
        d.room = 12;   // "row one\n" (8) and 4 bytes of the next
        uc_log::printer::RowFile f{d.writer()};
        f.attach(99, "t.rttlog");
        f.keepWhileFailing();
        f.row("row one");
        f.row("row two");
        f.row("row three");
        auto const said = f.flush();
        CHECK(said && said->contains("errno 122") && said->contains("wait"),
              "a failed write: said, the rows wait");
        CHECK(!f.allWritten() && f.lostRows() == 0, "not written, and not lost");
        f.row("row four");
        CHECK(!f.flush() && !f.allWritten(), "still failing: said once, still not written");
        d.room           = static_cast<std::size_t>(-1);
        auto const again = f.flush();
        CHECK(again && again->contains("again: 0 rows lost"), "space again: said, none lost");
        CHECK(f.allWritten(), "every row written");
        CHECK(lines(d.data)
                == (std::vector<std::string>{"row one", "row two", "row three", "row four"}),
              "each row once, whole, the broken one gone on where it broke off");
    }
    {
        Disk d;
        d.room = 0;
        uc_log::printer::RowFile f{d.writer()};
        f.attach(99, "t.rttlog");
        f.keepWhileFailing();
        std::string const row(1024, 'x');
        for(std::size_t n = 0; n <= uc_log::printer::RowFile::keptLimit / row.size(); ++n) {
            f.row(row);
        }
        static_cast<void>(f.flush());
        CHECK(f.lostRows() != 0, "more than keptLimit: dropped, counted");
        d.room = static_cast<std::size_t>(-1);
        f.row("after");
        static_cast<void>(f.flush());
        CHECK(f.allWritten() && d.data == "after\n", "and the rows behind them written");
    }
    {
        // kept rows that outgrow keptLimit later in the episode: the person was told they wait, so the drop is said
        Disk d;
        d.room = 0;
        uc_log::printer::RowFile f{d.writer()};
        f.attach(99, "t.rttlog");
        f.keepWhileFailing();
        f.row("first");
        auto const waits = f.flush();
        CHECK(waits && waits->contains("wait"), "a failed write: the rows wait");
        std::string const row(1024, 'x');
        for(std::size_t n = 0; n <= uc_log::printer::RowFile::keptLimit / row.size(); ++n) {
            f.row(row);
        }
        auto const dropped = f.flush();
        CHECK(dropped && dropped->contains("still fails") && dropped->contains("dropped")
                && dropped->contains("in no log file") && f.lostRows() != 0,
              "past keptLimit: the drop said, the rows counted");
        auto const lost = f.lostRows();
        f.row("more");
        CHECK(!f.flush() && f.lostRows() == lost,
              "rows behind the drop wait again; nothing said twice");
        d.room = static_cast<std::size_t>(-1);
        f.row("after");
        auto const again = f.flush();
        CHECK(again && again->contains(fmt::format("again: {} rows lost", lost)),
              "space again: the rows lost meanwhile said");
        CHECK(f.allWritten() && d.data == "more\nafter\n", "and the rows behind them written");
    }
    {
        // a kept write that broke inside a row, then a drop past keptLimit before anything more went out: the half
        // row stays on disk, so the next row starts on a new line
        Disk d;
        d.room = 12;   // "row one\n" (8) and 4 bytes of the next
        uc_log::printer::RowFile f{d.writer()};
        f.attach(99, "t.rttlog");
        f.keepWhileFailing();
        f.row("row one");
        f.row("row two");
        f.row("row three");
        auto const waits = f.flush();
        CHECK(waits && waits->contains("wait") && d.data == "row one\nrow ",
              "a write broken inside a row: the rows wait, half a row on disk");
        std::string const row(1024, 'x');
        auto const        many = uc_log::printer::RowFile::keptLimit / row.size() + 1;
        for(std::size_t n = 0; n != many; ++n) { f.row(row); }
        auto const dropped = f.flush();
        CHECK(dropped && dropped->contains("dropped") && f.lostRows() == 2 + many,
              "past keptLimit before anything more went out: dropped, the broken row counted too");
        d.room = static_cast<std::size_t>(-1);
        f.row("after");
        auto const again = f.flush();
        CHECK(again && f.allWritten(), "space again: said, every row behind the drop written");
        CHECK(lines(d.data) == (std::vector<std::string>{"row one", "row ", "after"}),
              "the next row starts on a new line, never glued to the half row");
    }
}
}   // namespace

int main(int    argc,
         char** argv) {
    return uc_log::test::run(argc,
                             argv,
                             {
                               {"cases", cases},
                               { "kept",  kept},
    });
}
