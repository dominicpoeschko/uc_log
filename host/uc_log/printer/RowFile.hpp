#pragma once

// A log file written row by row (the .rttlog, the .status.log): rows are collected and written with write(2), and a
// write that fails or comes up short is never silent (an ofstream at a full disk or quota fails without a word and
// leaves half a row that the next one is glued to).
// - a failed write: said once per episode, with errno; the rows that could not be written are counted and dropped
//   (the file cannot hold them; keeping them would grow without bound);
// - a short write that left half a row on disk: the next write starts with a newline, so no row is glued to it;
// - when writes work again: said, with the number of rows lost meanwhile.
// With keepWhileFailing() the rows a failed write could not take wait for the next flush instead (it goes on where
// that write broke off), up to keptLimit bytes: for an owner that holds new rows back while the file fails (a probe
// that is told only what is in the file holds the log then), so nothing is lost while the disk is full. Past
// keptLimit they are dropped as without it, said once (they are in no log file; the rows behind them wait again), and
// allWritten() is true again once a write works: an owner that moves its place on it moves it over them - holding it
// there would stop the log for good.

#include "uc_log/detail/Lifetimebound.hpp"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <fmt/format.h>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace uc_log::printer {

class RowFile {
public:
    using WriteF = std::function<ssize_t(int, void const*, std::size_t)>;

    /// The most bytes keepWhileFailing() keeps; more are dropped as without it (the memory stays bounded).
    static constexpr std::size_t keptLimit{std::size_t{16} * 1024 * 1024};

    explicit RowFile(WriteF write UC_LOG_LIFETIMEBOUND
                     = [](int         fd,
                          void const* data,
                          std::size_t size) { return ::write(fd, data, size); })
      : write_{std::move(write)} {}

    RowFile(RowFile const&)            = delete;
    RowFile& operator=(RowFile const&) = delete;

    ~RowFile() { close(); }

    /// A new file (truncated); false: it could not be opened (errno).
    bool open(std::filesystem::path const& path) {
        close();
        path_ = path;
        size_ = 0;
        fd_   = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        return fd_ >= 0;
    }

    /// For tests: write to `fd` (not owned).
    void attach(int                   fd,
                std::filesystem::path path) {
        close();
        fd_    = fd;
        owned_ = false;
        path_  = std::move(path);
    }

    [[nodiscard]] bool isOpen() const { return fd_ >= 0; }

    /// The bytes written into the file so far; with allWritten(), the end of its last row.
    [[nodiscard]] std::uint64_t size() const { return size_; }

    /// Rows a failed write could not take are written by the next flush(), up to keptLimit; `keep` false: they are lost
    /// again, from the next failed write on.
    void keepWhileFailing(bool keep = true) { keep_ = keep; }

    /// Every row given so far is in the file: nothing waits, and nothing was dropped since the last write that
    /// worked (true without a file: there is nothing to write into).
    [[nodiscard]] bool allWritten() const { return fd_ < 0 || (pending_.empty() && !failing_); }

    [[nodiscard]] std::filesystem::path const& path() const UC_LOG_LIFETIMEBOUND { return path_; }

    /// One whole row, its newline included; written by the next flush().
    void row(std::string_view text) {
        pending_ += text;
        if(text.empty() || text.back() != '\n') { pending_ += '\n'; }
    }

    /// Writes what was collected. A sentence for the person when something changed: a write failed (with errno and the
    /// rows lost so far) or works again (with the rows lost meanwhile); nullopt otherwise.
    std::optional<std::string> flush() {
        if(pending_.empty() || fd_ < 0) { return std::nullopt; }
        if(midRow_ && !writeAll("\n")) {
            written_ = 0;   // nothing of the rows went out
            return failed();
        }
        midRow_ = false;
        if(!writeAll(pending_)) { return failed(); }
        pending_.clear();
        resumes_ = false;
        if(!failing_) { return std::nullopt; }
        failing_        = false;
        dropping_       = false;
        auto const lost = std::exchange(lostRows_, 0);
        return fmt::format("writing {} again: {} row{} lost while it failed",
                           path_.string(),
                           lost,
                           lost == 1 ? "" : "s");
    }

    [[nodiscard]] std::size_t lostRows() const { return lostRows_; }

private:
    // the whole of `text` (short writes continued); false at the first failed write - `written_` says how far it got
    bool writeAll(std::string_view text) {
        written_ = 0;
        while(written_ < text.size()) {
            auto const rest = text.substr(written_);
            auto const n    = write_(fd_, rest.data(), rest.size());
            if(n < 0) {
                if(errno == EINTR) { continue; }
                errno_ = errno;
                return false;
            }
            if(n == 0) {
                errno_ = ENOSPC;
                return false;
            }
            written_ += static_cast<std::size_t>(n);
            size_ += static_cast<std::uint64_t>(n);
        }
        return true;
    }

    std::optional<std::string> failed() {
        // whether the file now ends inside a row: the one this write broke off in, or the one an earlier kept write
        // broke off in that this one did not get to
        bool const cut = written_ != 0 ? pending_[written_ - 1] != '\n' : resumes_;
        if(keep_ && pending_.size() <= keptLimit) {
            // the next write goes on where this one broke off
            pending_.erase(0, written_);
            resumes_ = cut;
            if(std::exchange(failing_, true)) { return std::nullopt; }
            return fmt::format(
              "writing {} failed: {} (errno {}) - its rows wait in the printer until it "
              "works again",
              path_.string(),
              std::generic_category().message(errno_),
              errno_);
        }
        // rows written whole stay; the row the write broke off in is lost too, and the next write starts on a new line
        auto const rest = std::string_view{pending_}.substr(written_);
        auto const rows = static_cast<std::size_t>(std::count(rest.begin(), rest.end(), '\n'));
        midRow_         = midRow_ || cut;
        resumes_        = false;
        lostRows_ += rows;
        pending_.clear();
        // kept rows that outgrew keptLimit: the person was told they wait, so the drop is said too (once)
        bool const startsDropping = keep_ && !std::exchange(dropping_, true);
        if(std::exchange(failing_, true) && !startsDropping) { return std::nullopt; }
        if(keep_) {
            return fmt::format(
              "writing {} still fails: {} (errno {}) - more than {} MiB of rows waited "
              "for it, {} row{} dropped so far (they are in no log file), the rest of the "
              "log goes on in the printer",
              path_.string(),
              std::generic_category().message(errno_),
              errno_,
              keptLimit / (std::size_t{1024} * 1024),
              lostRows_,
              lostRows_ == 1 ? "" : "s");
        }
        return fmt::format(
          "writing {} failed: {} (errno {}) - {} row{} lost so far, the rest of the log goes on in "
          "the "
          "printer",
          path_.string(),
          std::generic_category().message(errno_),
          errno_,
          lostRows_,
          lostRows_ == 1 ? "" : "s");
    }

    void close() {
        if(fd_ >= 0 && owned_) { ::close(fd_); }
        fd_    = -1;
        owned_ = true;
    }

    WriteF                write_;
    int                   fd_{-1};
    bool                  owned_{true};
    std::filesystem::path path_;
    std::string           pending_;
    std::size_t           written_{};
    std::uint64_t         size_{};   // of the file
    bool                  midRow_{};
    bool                  keep_{};
    bool resumes_{};   // pending_ begins with the rest of a row whose start is in the file
    bool failing_{};
    bool dropping_{};   // with keep_: rows were dropped past keptLimit in this episode (said)
    std::size_t lostRows_{};
    int         errno_{};
};

}   // namespace uc_log::printer
