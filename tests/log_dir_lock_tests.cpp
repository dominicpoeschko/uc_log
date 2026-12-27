// printer/LogDirLock.hpp: one printer a log directory - the second is told, whoever held it is forgotten with it.
#include "support/Check.hpp"
#include "uc_log/printer/LogDirLock.hpp"

#include <array>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using uc_log::printer::LogDirLock;

struct Directory {
    std::filesystem::path path;

    Directory() {
        std::string name
          = (std::filesystem::temp_directory_path() / "log_dir_lock_XXXXXX").string();
        CHECK(::mkdtemp(name.data()) != nullptr, "a directory for the test");
        path = name;
    }

    Directory(Directory const&)            = delete;
    Directory& operator=(Directory const&) = delete;

    ~Directory() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void theSecondIsTold() {
    Directory const d;
    auto const      logDir = d.path / "rtt_log" / "app";
    {
        auto const first = LogDirLock::take(logDir);
        CHECK(first.has_value(), "the first one has it, the directory made");
        auto const second = LogDirLock::take(logDir);
        CHECK(!second && second.error().contains("another printer already serves")
                && second.error().contains(logDir.string()),
              "the second one is told, with the directory");
        CHECK(LogDirLock::take(d.path / "rtt_log" / "app_log").has_value(),
              "another target's directory is another one");
        CHECK(!LogDirLock::take(logDir), "a refused one took nothing away");
    }
    CHECK(LogDirLock::take(logDir).has_value(),
          "ended: free again, the file left there says nothing");
}

void aKilledOneLeavesItFree() {
    Directory const    d;
    std::array<int, 2> ready{};
    CHECK(::pipe(ready.data()) == 0, "a pipe");
    auto const child = ::fork();
    if(child == 0) {
        auto const held = LogDirLock::take(d.path);
        char const got  = held ? 'y' : 'n';
        static_cast<void>(::write(ready[1], &got, 1));
        while(true) { ::pause(); }
    }
    char got{};
    CHECK(::read(ready[0], &got, 1) == 1 && got == 'y', "the other printer has it");
    CHECK(!LogDirLock::take(d.path), "held by another process");
    ::kill(child, SIGKILL);
    int status{};
    ::waitpid(child, &status, 0);
    CHECK(LogDirLock::take(d.path).has_value(), "killed: free at once");
    ::close(ready[0]);
    ::close(ready[1]);
}

void aDirectoryThatTakesNoFileIsNoReason() {
    CHECK(LogDirLock::take("/proc/no_log_here").has_value(), "the log files say that themselves");
}

}   // namespace

int main(int    argc,
         char** argv) {
    return uc_log::test::run(
      argc,
      argv,
      {
        {                    "theSecondIsTold",                     theSecondIsTold},
        {             "aKilledOneLeavesItFree",              aKilledOneLeavesItFree},
        {"aDirectoryThatTakesNoFileIsNoReason", aDirectoryThatTakesNoFileIsNoReason},
    });
}
