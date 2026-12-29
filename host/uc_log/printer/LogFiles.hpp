#pragma once

// The printer's files in --log_dir: `<time>.rttlog` (every decoded line, RFC 4180 CSV, printer/LogFormat.hpp) and its
// `<time>.status.log` (the MessageLog's rows). A new directory or a re-enable starts a new pair. Rows go out in
// batches: scripts read the .rttlog while the printer runs, and a line is on disk flushPeriod later at most.

#include "uc_log/detail/Lifetimebound.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/LogEntry.hpp"
#include "uc_log/printer/LogFormat.hpp"
#include "uc_log/printer/MessageLog.hpp"
#include "uc_log/printer/RowFile.hpp"
#include "uc_log/printer/SocketPortStatus.hpp"
#include "uc_log/printer/WrittenLog.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fmt/format.h>
#include <functional>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace uc_log::printer {

class LogFiles {
public:
    using Clock   = printer::Clock;
    using StatusF = std::function<void(LogFileStatus, std::string_view)>;

    static constexpr auto flushPeriod = std::chrono::milliseconds{100};

    /// `status`: the TUI's log-file badge (Active / Error and the path).
    LogFiles(MessageLog& messages UC_LOG_LIFETIMEBOUND,
             StatusF status       UC_LOG_LIFETIMEBOUND,
             std::string const&   dir)
      : messages_{messages}
      , status_{std::move(status)} {
        std::scoped_lock<std::mutex> const lock{mutex_};
        openUnlocked(dir);
    }

    LogFiles(LogFiles const&)            = delete;
    LogFiles& operator=(LogFiles const&) = delete;

    /// With flushOnlyWhenAsked: at the next flush() that wrote every row into the old file (while writes into it
    /// fail, its rows wait for it there).
    void changeDir(std::string const& dir) {
        std::scoped_lock<std::mutex> const lock{mutex_};
        if(byOwner_) {
            nextDir_ = dir;
            return;
        }
        nextDir_.reset();
        openUnlocked(dir);
    }

    /// The rows are written only by flush(), not every flushPeriod, a new directory taken only there, and rows a
    /// failed write could not take wait for the next one (RowFile::keepWhileFailing): for an owner that keeps a place
    /// beside the log file (uc_log/probe/PlaceKeeper.hpp) and stores it right behind each flush, beside the file
    /// flush() names - no row the place covers is then missing in its file (rows behind the place may be there too)
    /// (but rows dropped past RowFile::keptLimit while writes fail: said, and the place moves over them once a write
    /// works). The owner flushes at least every flushPeriod.
    void flushOnlyWhenAsked() {
        std::scoped_lock<std::mutex> const lock{mutex_};
        byOwner_ = true;
        file_.keepWhileFailing();
    }

    /// As at the start: the rows are written every flushPeriod (that owner is gone). A directory that waits for a flush
    /// is taken by the next one.
    void flushByItself() {
        std::scoped_lock<std::mutex> const lock{mutex_};
        byOwner_ = false;
        file_.keepWhileFailing(false);
    }

    void setEnabled(bool enabled) {
        std::scoped_lock<std::mutex> const lock{mutex_};
        enabled_ = enabled;
    }

    std::filesystem::path path() const {
        std::scoped_lock<std::mutex> const lock{mutex_};
        return path_;
    }

    void add(std::chrono::system_clock::time_point recvTime,
             printer::LogEntry const&              entry) {
        std::scoped_lock<std::mutex> const lock{mutex_};
        if(!enabled_ || !file_.isOpen()) { return; }   // a file that did not open was said then
        std::ostringstream row;
        printer::logformat::writeEntry(row, recvTime, entry);
        file_.row(row.str());   // written by the flusher, not per line: a syscall per line
    }

    /// What the flusher does every flushPeriod; a failed write is said (printer/RowFile.hpp). Every row added so far
    /// is in the log file then (rows added while the file is switched off or did not open are in none), and the next
    /// one goes behind `size` of the file named - the new one, its header written, where a new directory was taken
    /// here. nullopt: not every row is written.
    std::optional<WrittenLog> flush() {
        std::scoped_lock<std::mutex> const lock{mutex_};
        if(auto const said = file_.flush()) { messages_.error(*said); }
        if(!file_.allWritten()) { return std::nullopt; }
        if(auto next = std::exchange(nextDir_, std::nullopt)) {
            openUnlocked(*next);
            if(auto const said = file_.flush()) { messages_.error(*said); }
            if(!file_.allWritten()) { return std::nullopt; }
        }
        return WrittenLog{.file = path_, .size = file_.size(), .ahead = {}};
    }

private:
    // under mutex_; MessageLog takes only its own lock, so saying something here is fine
    void openUnlocked(std::string const& dir) {
        if(auto const said = file_.flush()) { messages_.error(*said); }
        path_ = std::filesystem::path{dir}
              / fmt::format("{}.rttlog",
                            printer::logformat::toIso8601Utc(std::chrono::system_clock::now()));
        auto const opened = file_.open(path_);
        auto const why    = opened ? std::string{} : std::generic_category().message(errno);
        auto       status = path_;
        status.replace_extension(".status.log");
        messages_.openStatusFile(status);
        if(!opened) {
            messages_.error(fmt::format("failed to open logfile {:?}: {}", path_.string(), why));
            if(status_) { status_(LogFileStatus::error, path_.string()); }
        } else {
            std::ostringstream header;
            printer::logformat::writeHeader(header);
            file_.row(header.str());
            if(status_) { status_(LogFileStatus::active, path_.string()); }
        }
    }

    MessageLog&                messages_;
    StatusF                    status_;
    mutable std::mutex         mutex_;
    std::filesystem::path      path_;
    printer::RowFile           file_;
    bool                       enabled_{true};
    std::atomic<bool>          byOwner_{};   // flushOnlyWhenAsked
    std::optional<std::string> nextDir_{};   // with it: changeDir's, for the next flush
    // last: it stops (and joins) before the members it flushes go
    Clock::Thread flusher_{[this](std::stop_token const& stop) {
        while(!stop.stop_requested()) {
            Clock::sleep_for(flushPeriod);
            if(!byOwner_) { static_cast<void>(flush()); }
        }
    }};
};

}   // namespace uc_log::printer
