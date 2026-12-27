#pragma once
// One printer a log directory. The directory is the target's, and two printers on one target take turns at its RTT
// buffer: each gets a part of the log, and neither says so. The control socket's own refusal ("another printer already
// serves it") is no guard: it comes when the second one already reads, a failed bind does not stop logging, and two that
// start at one moment may both find nobody there.
//
// So a printer takes the lock on `printer.lock` in its --log_dir before it touches anything, and ends when another one
// has it. The kernel holds the lock, not the file: it is gone with the process, however that ends, and the file left
// there says nothing.
#include <cerrno>
#include <expected>
#include <fcntl.h>
#include <filesystem>
#include <fmt/format.h>
#include <string>
#include <sys/file.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace uc_log::printer {

class LogDirLock {
public:
    /// The directory is this printer's as long as the lock lives; the error: another printer has it. A directory that
    /// takes no file is no reason to end: the log files say that themselves.
    static std::expected<LogDirLock,
                         std::string>
    take(std::filesystem::path const& directory) {
        std::error_code ec;
        std::filesystem::create_directories(directory, ec);
        // (O_CLOEXEC: a build the printer starts must not keep the lock)
        int const fd
          = ::open((directory / "printer.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if(fd >= 0 && ::flock(fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK) {
            ::close(fd);
            return std::unexpected{
              fmt::format("another printer already serves {}: two on one target each get a part of "
                          "its log. Use that one, or end it first",
                          directory.string())};
        }
        return LogDirLock{fd};
    }

    LogDirLock(LogDirLock&& other) noexcept
      : fd_{std::exchange(other.fd_,
                          -1)} {}

    LogDirLock(LogDirLock const&)            = delete;
    LogDirLock& operator=(LogDirLock const&) = delete;
    LogDirLock& operator=(LogDirLock&&)      = delete;

    ~LogDirLock() {
        if(fd_ >= 0) { ::close(fd_); }
    }

private:
    explicit LogDirLock(int fd) : fd_{fd} {}

    int fd_;
};

}   // namespace uc_log::printer
