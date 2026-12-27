// uc_log_probe_tool: one thing done through a Kvasir debug probe - list, status, attach, halt, go, reset, flash, verify,
// erase, dump, read, write - and the program ends. What it takes, does and returns: uc_log/probe/ProbeTool.hpp.
#include "uc_log/probe/ProbeTool.hpp"

#include <cstdio>
#include <exception>
#include <fmt/format.h>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

int main(int    argc,
         char** argv) {
    try {
        std::vector<std::string> args;   // without the program's name
        for(int i = 1; i < argc; ++i) { args.emplace_back(*std::next(argv, i)); }
        auto const exit = uc_log::probe::tool::run<uc_log::probe::TcpConnector>(
          args,
          [](std::string_view line) {
              fmt::print("{}\n", line);
              std::fflush(stdout);
          },
          [](std::string_view line) { fmt::print(stderr, "{}\n", line); });
        return static_cast<int>(exit);
    } catch(std::exception const& e) {
        fmt::print(stderr, "{}\n", e.what());
        return static_cast<int>(uc_log::probe::tool::Exit::failed);
    }
}
