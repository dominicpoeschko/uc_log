// The printer's services out of main (host/uc_log/printer/): the printer's own log rows, the loss-ledger watch on the
// virtual clock against a fake target, and the .rttlog / .status.log pair of LogFiles.
#include "support/Check.hpp"
#include "support/FakeTargetPort.hpp"
#include "uc_log/printer/BootRows.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/CortexM.hpp"
#include "uc_log/printer/LogFiles.hpp"
#include "uc_log/printer/LossLedgerWatch.hpp"
#include "uc_log/printer/MapFacts.hpp"
#include "uc_log/printer/MessageLog.hpp"
#include "uc_log/printer/RunningImage.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
using std::chrono_literals::operator""ms;
using std::chrono_literals::operator""s;
namespace fs = std::filesystem;

fs::path scratch(std::string const& name) {
    auto const dir
      = fs::temp_directory_path() / ("uc_log_printer_services_" + std::to_string(::getpid()));
    fs::create_directories(dir);
    return dir / name;
}

std::vector<std::string> lines(fs::path const& path) {
    std::ifstream            in{path};
    std::vector<std::string> out;
    for(std::string line; std::getline(in, line);) { out.push_back(line); }
    return out;
}

void bootRows() {
    auto const r = uc_log::printer::unreadBootsRow(2, 5, 7);
    CHECK(r.channel.channel == uc_log::printer::unreadBootsChannel && r.module == "uc_log"
            && r.logLevel == uc_log::LogLevel::warn && r.fileName == "uc_log_printer"
            && r.functionName == "printer" && r.parsedOk,
          "the printer's own row: its channel, module, level and site");
    CHECK(r.logMsg == "⚠ 2 boots passed unread (boots that logged 5 -> 7)", "unread boots, plural");
    CHECK(uc_log::printer::unreadBootsRow(1, 5, 6).logMsg
            == "⚠ 1 boot passed unread (boots that logged 5 -> 6)",
          "and singular");
    CHECK(uc_log::printer::bootCountRestartRow("the printer's download wrote over the target's RAM")
              .logMsg
            == "⚠ the boot count starts again: the printer's download wrote over the target's RAM",
          "the boot count restart, and why");
    CHECK(
      uc_log::printer::bootCountRestartRow(
        "the target's RAM was not kept: the probe reset the chip")
          .logMsg
        == "⚠ the boot count starts again: the target's RAM was not kept: the probe reset the chip",
      "a restart for another cause names that one");
}

void lossLedgerWatch() {
    auto const map = scratch("ledger.map");
    std::ofstream{map}
      << "20079780 20079780       20     1                 uc_log::Detail::LossMembers<B, L, "
         "2u>::lossLedger\n";
    uc_log::printer::MapFacts    facts{map};
    uc_log::printer::MessageLog  messages;
    std::atomic<int>             countedTrue{0};
    std::atomic<int>             countedFalse{0};
    std::atomic<int>             reads{0};
    uc_log::printer::TargetLoss  loss;
    std::mutex                   lossMutex;
    std::vector<std::byte> const ledger = [] {
        // ring 0: 10 lost, 0 reported; the no-ring slot: nothing
        std::vector<std::byte> raw(32);
        raw[0] = std::byte{10};
        return raw;
    }();
    uc_log::test::FakeTargetPort port{
      [&](std::span<uc_log::printer::TargetOp const> ops) -> uc_log::printer::TargetPort::Result {
          uc_log::printer::Clock::sleep_for(1ms);
          auto const* r = std::get_if<uc_log::printer::target_op::Read>(&ops.front());
          if(r == nullptr || r->address != 0x2007'9780U || r->size != 0x20) {
              return std::unexpected{std::string{"not the ledger"}};
          }
          ++reads;
          return std::vector<std::vector<std::byte>>{ledger};
      }};
    uc_log::printer::HexBuildId hex{scratch("ledger.hex")};   // (no build id in the map: not asked)
    {
        uc_log::printer::LossLedgerWatch const watch{
          facts,
          port,
          loss,
          lossMutex,
          messages,
          [&](bool counted) { ++(counted ? countedTrue : countedFalse); },
          hex,
          [] { return false; }};
        uc_log::printer::Clock::sleep_for(9s);
        CHECK(countedTrue == 1 && countedFalse == 0, "the map has a ledger: counted, once");
        CHECK(reads >= 3, "read every 2 s");
        auto const said = messages.newest(10);
        CHECK(said.size() == 1 && said[0].level == "error"
                && said[0].text.contains("10 log records"),
              "a ring quiet after its loss is said once");
        std::ofstream{map}
          << "20079440 20079440       48     4                 uc_log::X::rttControlBlock\n";
        fs::last_write_time(map, fs::last_write_time(map) + 1s);
        uc_log::printer::Clock::sleep_for(3s);
        CHECK(countedFalse == 1, "a rebuilt map without a ledger: not counted");
    }
    fs::remove(map);
}

// The target runs another image than the build's (the firmware check says so): its RAM at the ledger's address is no
// ledger - 80's words read as 116's said "150000 log records from an interrupt level that has no RTT ring" on the
// bench. Not read then; once the build's image runs, the watch starts over (else that count hid the real ones).
void lossLedgerOfAnotherImage() {
    auto const map = scratch("ledger_other.map");
    std::ofstream{map}
      << "20079780 20079780       20     1                 uc_log::Detail::LossMembers<B, L, "
         "2u>::lossLedger\n";
    uc_log::printer::MapFacts   facts{map};
    uc_log::printer::MessageLog messages;
    uc_log::printer::TargetLoss loss;
    std::mutex                  lossMutex;
    std::atomic<bool>           other{false};          // what the firmware check says
    std::atomic<std::uint32_t> noRingLost{150'000U};   // what the RAM at the ledger's address holds
    std::atomic<int>           readsOfOther{0};
    std::atomic<int>           reads{0};
    uc_log::test::FakeTargetPort port{
      [&](std::span<uc_log::printer::TargetOp const>) -> uc_log::printer::TargetPort::Result {
          uc_log::printer::Clock::sleep_for(1ms);
          ++(other ? readsOfOther : reads);
          // ring 0: nothing; the no-ring slot (16 bytes on): its lost count
          std::vector<std::byte> raw(32);
          for(std::size_t i = 0; i != 4; ++i) {
              raw[16 + i] = std::byte{static_cast<std::uint8_t>(noRingLost.load() >> (8U * i))};
          }
          return std::vector<std::vector<std::byte>>{raw};
      }};
    uc_log::printer::HexBuildId hex{scratch("ledger_other.hex")};
    {
        uc_log::printer::LossLedgerWatch const watch{facts,
                                                     port,
                                                     loss,
                                                     lossMutex,
                                                     messages,
                                                     [](bool) {},
                                                     hex,
                                                     [&] { return other.load(); }};
        // the check has not spoken yet: what is there is read, whosever it is
        uc_log::printer::Clock::sleep_for(3s);
        CHECK(messages.newest(10).size() == 1, "before the check: read and said");
        other                  = true;   // the check: another image
        auto const readsBefore = reads.load();
        uc_log::printer::Clock::sleep_for(7s);
        CHECK(readsOfOther == 0 && reads == readsBefore, "another image's RAM: not read");
        CHECK(messages.newest(10).size() == 1, "nothing more said");
        noRingLost = 5;   // the build's image runs, its own count
        other      = false;
        uc_log::printer::Clock::sleep_for(5s);
        CHECK(reads > readsBefore, "the build's image: read again");
        auto const said = messages.newest(10);
        CHECK(said.size() == 2 && said[1].text.starts_with("5 log records from an interrupt level"),
              "its own count said: the watch started over");
    }
    fs::remove(map);
}

// A build with a loss ledger as its files say it, and a target that runs it or another image. The map names the ledger,
// the boot words, the build-id note and the vector table; the hex file holds 4 bytes at 0x10000000 and the note. The
// files' times are the case's to set, in seconds behind the first map's.
struct LedgerBuild {
    static constexpr std::uint32_t tableAt  = 0x1000'0000U;
    static constexpr std::uint32_t wordsAt  = 0x2000'0000U;
    static constexpr std::uint32_t ledgerAt = 0x2007'9780U;
    static constexpr std::uint32_t movedTo  = 0x2007'9790U;   // where a rebuilt map has the ledger
    static constexpr std::uint32_t epoch    = 0x1234'5678U;

    fs::path           map;
    fs::path           hexPath;
    fs::file_time_type firstMap{timeOfNew(map)};

    // what the target's memory holds
    std::atomic<std::uint32_t> vtor{tableAt};
    std::atomic<std::uint8_t>  firstOfId{
      0xA0};   // the build id in the boot words: this, then A1 A2 ... A7
    std::atomic<std::uint32_t> noRingLost{
      0};   // the no-ring slot's lost count of a ledger at ledgerAt
    std::atomic<std::uint32_t>   atMoved{0};   // and of one at movedTo
    std::atomic<int>             looks{0};
    uc_log::test::FakeTargetPort port{
      [this](std::span<uc_log::printer::TargetOp const> ops) { return answer(ops); }};

    explicit LedgerBuild(std::string const& name)
      : map{scratch(name + ".map")}
      , hexPath{scratch(name + ".hex")} {
        writeMap(ledgerAt, 0s);
        writeHex(0xA0, 0s);
    }

    ~LedgerBuild() {
        std::error_code ec;
        fs::remove(map, ec);
        fs::remove(hexPath, ec);
    }

    LedgerBuild(LedgerBuild const&)            = delete;
    LedgerBuild& operator=(LedgerBuild const&) = delete;

    void writeMap(std::uint32_t        ledger,
                  std::chrono::seconds at) {
        std::ofstream{map} << fmt::format(
          "{0:08x} {0:08x}       20     1                 uc_log::Detail::LossMembers<B, L, "
          "2u>::lossLedger\n"
          "20000000 20000000       14     4                 uc_log_boot_words\n"
          "10000004 10000004        0     1         _LINKER_build_id_ = .\n"
          "10000000 10000000        0     1         _LINKER_vectors_start_ = .\n",
          ledger);
        fs::last_write_time(map, firstMap + at);
    }

    // the note's hash: `first`, then A1 A2 ... B3; nullopt: no note, a hex file of another layout
    void writeHex(std::optional<std::uint8_t> first,
                  std::chrono::seconds        at) {
        if(first) {
            auto const sum = static_cast<std::uint8_t>(0x34U + 0xA0U - *first);
            std::ofstream{hexPath} << fmt::format(
              ":020000041000EA\n"
              ":1000000001020304040000001400000003000000CB\n"
              ":10001000474E5500{:02X}A1A2A3A4A5A6A7A8A9AAAB{:02X}\n"
              ":08002000ACADAEAFB0B1B2B35C\n"
              ":00000001FF\n",
              *first,
              sum);
        } else {
            std::ofstream{hexPath} << ":020000041000EA\n"
                                      ":0400000001020304F2\n"
                                      ":00000001FF\n";
        }
        fs::last_write_time(hexPath, firstMap + at);
    }

private:
    // creates the file, empty
    static fs::file_time_type timeOfNew(fs::path const& file) {
        std::ofstream{file}.close();
        return fs::last_write_time(file);
    }

    uc_log::printer::TargetPort::Result answer(std::span<uc_log::printer::TargetOp const> ops) {
        uc_log::printer::Clock::sleep_for(1ms);
        ++looks;
        std::vector<std::vector<std::byte>> out;
        auto const put = [](std::vector<std::byte>& raw, std::size_t at, std::uint32_t word) {
            for(std::size_t i = 0; i != 4; ++i) {
                raw[at + i] = static_cast<std::byte>((word >> (8U * i)) & 0xFFU);
            }
        };
        for(auto const& op : ops) {
            auto const* r = std::get_if<uc_log::printer::target_op::Read>(&op);
            if(r == nullptr) { return std::unexpected{std::string{"only reads"}}; }
            std::vector<std::byte> raw(r->size);
            if(r->address == ledgerAt || r->address == movedTo) {
                put(raw, 16, r->address == ledgerAt ? noRingLost : atMoved);
            } else if(r->address == uc_log::printer::cortex_m::vtor) {
                put(raw, 0, vtor);
            } else if(r->address == wordsAt && r->size >= 20) {
                put(raw, 0, epoch);
                put(raw, 12, (0xA3A2'A100U | std::uint32_t{firstOfId}) ^ epoch);
                put(raw, 16, 0xA7A6'A5A4U ^ epoch);
            } else {
                return std::unexpected{std::string{"another address"}};
            }
            out.push_back(std::move(raw));
        }
        return out;
    }
};

// The firmware check has said nothing against the image (a RAM image it could not check, a board reset into its flash
// since, a build made anew while the old one runs): the ledger counts only with the signs of the build read with it. What
// stood at its address before was told as "150000 log records", and kept as told it hid every real loss below it.
void lossLedgerOfTheRunningImage() {
    LedgerBuild                 build{"ledger_signs"};
    uc_log::printer::MapFacts   facts{build.map};
    uc_log::printer::HexBuildId hex{build.hexPath};
    uc_log::printer::MessageLog messages;
    uc_log::printer::TargetLoss loss;
    std::mutex                  lossMutex;
    build.vtor       = 0x1000'8000U;
    build.noRingLost = 150'000U;
    uc_log::printer::LossLedgerWatch const
      watch{facts, build.port, loss, lossMutex, messages, [](bool) {}, hex, [] { return false; }};
    uc_log::printer::Clock::sleep_for(5s);
    CHECK(build.looks >= 2 && messages.newest(10).empty(),
          "another image's vector table in use: what is there is no ledger");
    build.vtor = 0;
    uc_log::printer::Clock::sleep_for(5s);
    CHECK(messages.newest(10).empty(), "no table in use (a boot ROM runs): nor is it then");
    build.vtor      = LedgerBuild::tableAt;
    build.firstOfId = 0;
    uc_log::printer::Clock::sleep_for(5s);
    CHECK(messages.newest(10).empty(), "another build with its table at the same address: nor");
    build.firstOfId  = 0xA0;
    build.noRingLost = 5;
    uc_log::printer::Clock::sleep_for(5s);
    auto const said = messages.newest(10);
    CHECK(said.size() == 1 && said[0].text.starts_with("5 log records from an interrupt level"),
          "the build runs: its own count, not hidden by what was read before");
    // built again: the files are the new build's, the target still runs the one before
    build.noRingLost = 150'000U;
    build.writeHex(0xB0, 1s);
    uc_log::printer::Clock::sleep_for(5s);
    CHECK(messages.newest(10).size() == 1, "the old build runs: its RAM is not the new one's");
    // a hex file with no note where the map names one: written in a moment, or never - then the table says it alone
    build.noRingLost = 7;
    build.writeHex(std::nullopt, 2s);
    uc_log::printer::Clock::sleep_for(5s);
    CHECK(messages.newest(10).size() == 1, "no note in the hex file yet: waited for");
    uc_log::printer::Clock::sleep_for(12s);
    auto const alone = messages.newest(10);
    CHECK(
      alone.size() == 2
        && std::ranges::any_of(alone,
                               [](auto const& m) { return m.text.starts_with("7 log records"); }),
      "and none comes: the ledger is read by the vector table's word");
}

// A rebuild under a running printer, looked at between its two files: the linker has written the new map, the hex file is
// still the old build's - the one the target runs. The two builds' signs agree there, and the new map's ledger address
// holds the running image's other data.
void lossLedgerOfAHalfBuiltTree() {
    LedgerBuild                 build{"ledger_half_built"};
    uc_log::printer::MapFacts   facts{build.map};
    uc_log::printer::HexBuildId hex{build.hexPath};
    uc_log::printer::MessageLog messages;
    uc_log::printer::TargetLoss loss;
    std::mutex                  lossMutex;
    uc_log::printer::LossLedgerWatch const
      watch{facts, build.port, loss, lossMutex, messages, [](bool) {}, hex, [] { return false; }};
    auto const said = [&](std::string_view begin) {
        auto const all = messages.newest(10);
        return std::ranges::any_of(all, [&](auto const& m) { return m.text.starts_with(begin); });
    };
    uc_log::printer::Clock::sleep_for(5s);
    CHECK(build.looks >= 2 && messages.newest(10).empty(), "the build runs, nothing lost");
    build.atMoved = 0xDEAD'BEEFU;
    build.writeMap(LedgerBuild::movedTo, 10s);
    uc_log::printer::Clock::sleep_for(5s);
    CHECK(messages.newest(10).empty(),
          "the new map with the old hex file: no ledger is read by it");
    build.writeHex(0xB0, 11s);
    uc_log::printer::Clock::sleep_for(5s);
    CHECK(messages.newest(10).empty(), "the build is there, the target runs the old one: nor");
    build.firstOfId = 0xB0;
    build.atMoved   = 9;
    uc_log::printer::Clock::sleep_for(5s);
    CHECK(messages.newest(10).size() == 1 && said("9 log records"),
          "the target flashed: the new build's ledger");
    // a hex file that stays older than its map (files copied, a step behind the hex file that writes the map again)
    build.noRingLost = 4;
    build.writeMap(LedgerBuild::ledgerAt, 20s);
    uc_log::printer::Clock::sleep_for(5s);
    CHECK(messages.newest(10).size() == 1, "a hex file older than the map: waited for");
    uc_log::printer::Clock::sleep_for(12s);
    CHECK(messages.newest(10).size() == 2 && said("4 log records"),
          "and none comes: the ledger is read, by the signs there are");
    build.atMoved = 0xDEAD'BEEFU;
    build.writeMap(LedgerBuild::movedTo, 30s);
    uc_log::printer::Clock::sleep_for(5s);
    CHECK(messages.newest(10).size() == 2, "the next map is waited for as the first");
}

void logFiles() {
    auto const dir = scratch("logs");
    fs::create_directories(dir);
    uc_log::printer::MessageLog                 messages;
    std::vector<uc_log::printer::LogFileStatus> states;
    {
        uc_log::printer::LogFiles files{
          messages,
          [&](uc_log::printer::LogFileStatus s, std::string_view) { states.push_back(s); },
          dir.string()};
        messages.status("hello");
        uc_log::printer::LogEntry e{0, std::string_view{}};
        e.logMsg   = "a line";
        e.parsedOk = true;
        files.add(std::chrono::system_clock::now(), e);
        uc_log::printer::Clock::sleep_for(uc_log::printer::LogFiles::flushPeriod * 3);
        auto const rtt = files.path();
        auto       log = lines(rtt);
        CHECK(states.size() == 1 && states[0] == uc_log::printer::LogFileStatus::active,
              "opened: Active");
        CHECK(log.size() == 2 && log[1].contains("a line"),
              "header and the row, flushed on the clock");
        auto status = rtt;
        status.replace_extension(".status.log");
        auto const st = lines(status);
        CHECK(st.size() == 1 && st[0].ends_with("[status] hello"), "the status row next to it");

        files.setEnabled(false);
        files.add(std::chrono::system_clock::now(), e);
        uc_log::printer::Clock::sleep_for(uc_log::printer::LogFiles::flushPeriod * 3);
        CHECK(lines(rtt).size() == 2, "disabled: nothing written");
        files.setEnabled(true);

        files.changeDir((dir / "missing" / "deeper").string());
        CHECK(states.size() == 2 && states[1] == uc_log::printer::LogFileStatus::error,
              "a directory that does not exist: Error");
        CHECK(messages.counts().errors == 1, "and said");
    }
    fs::remove_all(dir);
}

// LogFiles for an owner that keeps a place beside them (flushOnlyWhenAsked): no row reaches the file before flush(),
// whatever the time, and a new directory is taken only there, behind the rows of the old one.
// the owner goes (the printer changes to a probe that keeps no place): written by time again, no directory held back
void logFilesWithoutTheOwnerAgain() {
    auto const dir   = scratch("owner_gone");
    auto const moved = scratch("owner_gone_moved");
    fs::create_directories(dir);
    fs::create_directories(moved);
    uc_log::printer::MessageLog messages;
    uc_log::printer::LogFiles   files{messages, {}, dir.string()};
    files.flushOnlyWhenAsked();
    uc_log::printer::LogEntry e{0, std::string_view{}};
    e.logMsg   = "the owner's";
    e.parsedOk = true;
    files.add(std::chrono::system_clock::now(), e);
    auto const old = files.path();
    files.changeDir(moved.string());
    files.flushByItself();
    auto const by = [](auto const& there) {
        for(int i = 0; i != 100 && !there(); ++i) {
            uc_log::printer::Clock::sleep_for(uc_log::printer::LogFiles::flushPeriod);
        }
        return there();
    };
    CHECK(by([&] { return files.path().parent_path() == moved; }),
          "the directory that waited is taken without a flush() asked for");
    CHECK(lines(old).size() == 2 && lines(old)[1].contains("the owner's"),
          "its row in the old one's file");
    e.logMsg = "nobody's";
    files.add(std::chrono::system_clock::now(), e);
    CHECK(by([&] { return lines(files.path()).size() == 2; }), "the rows go out by themselves");
    files.changeDir(dir.string());
    CHECK(files.path().parent_path() == dir, "a directory is changed at once");
}

void logFilesForAnOwner() {
    auto const dir   = scratch("owned");
    auto const moved = scratch("owned_moved");
    fs::create_directories(dir);
    fs::create_directories(moved);
    uc_log::printer::MessageLog messages;
    {
        uc_log::printer::LogFiles files{messages, {}, dir.string()};
        files.flushOnlyWhenAsked();
        uc_log::printer::LogEntry e{0, std::string_view{}};
        e.logMsg   = "a line";
        e.parsedOk = true;
        files.add(std::chrono::system_clock::now(), e);
        uc_log::printer::Clock::sleep_for(uc_log::printer::LogFiles::flushPeriod * 5);
        auto const rtt = files.path();
        CHECK(lines(rtt).empty(), "nothing in the file before flush(), whatever the time");
        auto const into = files.flush();
        // where the file that takes the next row stands
        auto const standing = [&files] {
            return std::optional{
              uc_log::printer::WrittenLog{.file  = files.path(),
                                          .size  = fs::file_size(files.path()),
                                          .ahead = {}}
            };
        };
        CHECK(into == standing() && files.path().parent_path() == dir,
              "flush(): the file the rows are in, and its size behind them");
        CHECK(lines(rtt).size() == 2 && lines(rtt)[1].contains("a line"), "header and the row");

        files.changeDir(moved.string());
        CHECK(files.path() == rtt, "a new directory waits for the next flush");
        e.logMsg = "the old directory's";
        files.add(std::chrono::system_clock::now(), e);
        auto const changed = files.flush();
        CHECK(changed.has_value(), "which writes the old directory's rows");
        CHECK(lines(rtt).size() == 3 && lines(rtt)[2].contains("the old directory's"),
              "into its file");
        CHECK(files.path().parent_path() == moved && changed == standing(),
              "and then takes the new one: the file the next row goes to, as it stands");
        e.logMsg = "the new directory's";
        files.add(std::chrono::system_clock::now(), e);
        auto const next = files.flush();
        CHECK(next == standing() && files.path().parent_path() == moved,
              "the next rows: the new directory");
        CHECK(lines(files.path()).size() == 2, "header and the row there");

        // writes that fail (the file may not grow: RLIMIT_FSIZE, EFBIG): no directory, also from a flush in the same
        // episode that says nothing; the rows wait, and are written whole once it works again
        rlimit before{};
        CHECK(::getrlimit(RLIMIT_FSIZE, &before) == 0, "the file size limit");
        auto const previous = std::signal(SIGXFSZ, SIG_IGN);   // a write past it fails instead
        rlimit     tight    = before;
        tight.rlim_cur      = static_cast<rlim_t>(fs::file_size(files.path()) + 10);
        CHECK(::setrlimit(RLIMIT_FSIZE, &tight) == 0,
              "a file that cannot grow by more than 10 bytes");
        e.logMsg = "a row longer than the room the file has";
        files.add(std::chrono::system_clock::now(), e);
        CHECK(!files.flush(), "a failed write: its rows not written");
        CHECK(!files.flush(),
              "the next flush of the episode, which says nothing: not written either");
        CHECK(::setrlimit(RLIMIT_FSIZE, &before) == 0, "room again");
        std::signal(SIGXFSZ, previous);
        auto const again = files.flush();
        CHECK(again == standing(), "written now: the size counts what went in pieces");
        auto const there = lines(files.path());
        CHECK(there.size() == 3 && there[2].contains("a row longer than the room the file has"),
              "the row once, whole");
    }
    fs::remove_all(dir);
    fs::remove_all(moved);
}
}   // namespace

int main(int    argc,
         char** argv) {
    uc_log::printer::VirtualTime const virtualTime;
    auto const                         result
      = uc_log::test::run(argc,
                          argv,
                          {
                            {                    "bootRows",                     bootRows},
                            {             "lossLedgerWatch",              lossLedgerWatch},
                            {    "lossLedgerOfAnotherImage",     lossLedgerOfAnotherImage},
                            { "lossLedgerOfTheRunningImage",  lossLedgerOfTheRunningImage},
                            {  "lossLedgerOfAHalfBuiltTree",   lossLedgerOfAHalfBuiltTree},
                            {                    "logFiles",                     logFiles},
                            {          "logFilesForAnOwner",           logFilesForAnOwner},
                            {"logFilesWithoutTheOwnerAgain", logFilesWithoutTheOwnerAgain},
    });
    std::filesystem::remove_all(scratch("x").parent_path());
    return result;
}
