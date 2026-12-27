// The printer's side of LossPolicy::Counted (printer/TargetLoss.hpp): the lost-record found by its site and
// counted per channel, a catalog that does not know the site, the ledger decoded from raw bytes, a ring that
// stays quiet with an unannounced count reported once after 2 s, and the no-ring slot.
#include "support/Check.hpp"
#include "uc_log/printer/LostRecordLine.hpp"
#include "uc_log/printer/TargetLoss.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <sstream>
#include <string>
#include <vector>

namespace {

using uc_log::printer::LogEntry;
using uc_log::printer::SignatureInfo;

constexpr std::string_view lostLine{
  R"(("uc_log.hpp", 356, 3, 2086536[1/1000000]s, "uc_log", """""")⚠ 2106 log records lost on this channel (ring full, or no debugger))"};

// a function-local static that is never destroyed (no exit-time destructor in a test)
SignatureInfo const& lostSite() {
    static SignatureInfo const& site = *new SignatureInfo{
      "uc_log.record_frame",
      "RecordFrame<…>::reportLost<…>",
      "void "
      "uc_log::Detail::RecordFrame<uc_log::Detail::LevelBoundBackend<uc_log::ComBackend<uc_log::"
      "Tag::User>, "
      "(uc_log::LogLevel)2>, "
      "uc_log::Tag::User>::reportLost<uc_log::Detail::LossLedger<2u>::Mark>(uc_log::Detail::"
      "LossLedger<2u>::Mark)"};
    return site;
}

SignatureInfo const& otherSite() {
    static SignatureInfo const& site = *new SignatureInfo{"app", "main", "int main()"};
    return site;
}

void lostRecord() {
    LogEntry const entry{1, lostLine, &lostSite()};
    CHECK(entry.parsedOk, "the lost-record's header parses");
    auto const n = uc_log::printer::lostRecordCount(entry);
    CHECK(n && *n == 2106, "the lost-record is found by its site and carries its count");

    // the sign of an inline string (no catalog) counts the same: the text is shared (uc_log/detail/LostRecord.hpp)
    constexpr std::string_view inlineLine{
      R"(("uc_log.hpp", 356, 3, 2086536[1/1000000]s, "uc_log", """""")! 7 log records lost on this channel (ring full, or no debugger))"};
    LogEntry const inlineSign{1, inlineLine, &lostSite()};
    auto const     m = uc_log::printer::lostRecordCount(inlineSign);
    CHECK(m && *m == 7, "the lost-record with the '!' sign carries its count too");
    CHECK(uc_log::printer::lostRecordNumber("! 3 log records lost on this channel")
            == uc_log::printer::lostRecordNumber("⚠ 3 log records lost on this channel"),
          "both signs read alike");
    CHECK(!uc_log::printer::lostRecordNumber("! 3 boots passed unread")
            && !uc_log::printer::lostRecordNumber("? 3 log records lost on this channel")
            && !uc_log::printer::lostRecordNumber("!3 log records lost on this channel"),
          "another text, another sign, no space: none");

    LogEntry const notLost{1, lostLine, &otherSite()};
    CHECK(!uc_log::printer::lostRecordCount(notLost),
          "the same text from another site is just a line");

    LogEntry const oldCatalog{1, lostLine, nullptr};
    CHECK(!uc_log::printer::lostRecordCount(oldCatalog),
          "a catalog without the site: nothing recognised");

    constexpr std::string_view info{
      R"(("main.cpp", 12, 2, 5[1/1000]s, """""")⚠ 3 log records lost on this channel)"};
    LogEntry const plain{0, info, &lostSite()};
    CHECK(!uc_log::printer::lostRecordCount(plain), "not a warn line of module uc_log");

    uc_log::printer::TargetLoss loss;
    auto const                  text
      = loss.lostRecord(1, uc_log::test::need(n, "a lost-record count"), entry.ucTime.time);
    CHECK(text.contains("channel 1") && text.contains("2106 log records")
            && text.contains("2.087 s"),
          "the status message names the channel, the count and the time");
    static_cast<void>(loss.lostRecord(1, 4, entry.ucTime.time));
    static_cast<void>(loss.lostRecord(0, 1, entry.ucTime.time));
    CHECK(loss.total() == 2111, "counted over every channel");
}

std::vector<std::byte> ledgerBytes(std::vector<std::array<std::uint32_t,
                                                          2>> const& rings) {
    std::vector<std::byte> raw;
    for(auto const& r : rings) {
        for(auto const w : {r[0], r[1], 0x1234U, 0U}) {
            for(std::size_t i = 0; i != 4; ++i) {
                raw.push_back(std::byte{static_cast<std::uint8_t>(w >> (8U * i))});
            }
        }
    }
    return raw;
}

void ledger() {
    using Clock        = uc_log::printer::TargetLoss::Clock;
    auto const decoded = uc_log::printer::decodeLossLedger(ledgerBytes({
      { 7, 7},
      {12, 2},
      { 0, 0}
    }));
    CHECK(decoded.size() == 3 && decoded[1].lost == 12 && decoded[1].reported == 2,
          "decoded from raw bytes");
    CHECK(uc_log::printer::decodeLossLedger(std::vector<std::byte>(20)).empty(),
          "a size that is no whole slot");

    uc_log::printer::TargetLoss loss;
    auto const                  t0 = Clock::now();
    CHECK(loss.ledger(decoded, t0).empty(), "a pending count is not reported at once");
    CHECK(loss.ledger(decoded, t0 + std::chrono::seconds{1}).empty(), "nor after 1 s");
    auto const late = loss.ledger(decoded, t0 + std::chrono::seconds{3});
    CHECK(late.size() == 1 && late[0].contains("ring 1") && late[0].contains("10 log records"),
          "a ring quiet with 10 unannounced records: one message after 2 s");
    CHECK(loss.ledger(decoded, t0 + std::chrono::seconds{6}).empty(), "and only once");

    auto const reported = uc_log::printer::decodeLossLedger(ledgerBytes({
      { 7,  7},
      {12, 12},
      { 0,  0}
    }));
    CHECK(loss.ledger(reported, t0 + std::chrono::seconds{7}).empty(),
          "reported in-band: nothing to say");

    auto const noRing = uc_log::printer::decodeLossLedger(ledgerBytes({
      { 7,  7},
      {12, 12},
      { 3,  0}
    }));
    auto const told   = loss.ledger(noRing, t0 + std::chrono::seconds{8});
    CHECK(told.size() == 1 && told[0].contains("3 log records") && told[0].contains("no RTT ring"),
          "the no-ring slot is told at once");
    CHECK(loss.ledger(noRing, t0 + std::chrono::seconds{9}).empty(), "once");

    // the target booted again and counts from 0: what it loses then is new, also while it is less than was told before
    auto const rebooted = uc_log::printer::decodeLossLedger(ledgerBytes({
      {0, 0},
      {0, 0},
      {2, 0}
    }));
    auto const anew     = loss.ledger(rebooted, t0 + std::chrono::seconds{10});
    CHECK(anew.size() == 1 && anew[0].contains("2 log records"),
          "a count that went back starts again: the new boot's loss is told");
}

void maps() {
    // lld: the input section, then the demangled symbol with vma, lma, size (shortened)
    std::istringstream lld{
      "20079780 20079780       30     4         "
      "x.elf.lto.o:(.bss._ZN6uc_log6Detail11LossMembersIS2_Lj2EE10lossLedgerE)\n"
      "20079780 20079780       30     1                 uc_log::Detail::LossMembers<B, L, "
      "2u>::lossLedger\n"};
    std::size_t count = 0;
    auto const  a = uc_log::printer::findLossLedger(uc_log::printer::MapSymbols::parse(lld), count);
    CHECK(a && a->address == 0x2007'9780U && a->size == 0x30 && count == 1, "lld map");

    // GNU ld: the input section with its numbers on the next line, then the demangled symbol (spaces in it)
    std::istringstream gnu{
      " .bss._ZN6uc_log6Detail11LossMembersINS_20DefaultRttComBackendIS2_Lj2EE10lossLedgerE\n"
      "                0x20079780       0x30 /tmp/ccuMybFE.ltrans0.ltrans.o\n"
      "                0x20079780                uc_log::Detail::LossMembers<B, L, "
      "2u>::lossLedger\n"};
    auto const b = uc_log::printer::findLossLedger(uc_log::printer::MapSymbols::parse(gnu), count);
    CHECK(b && b->address == 0x2007'9780U && b->size == 0x30 && count == 1, "GNU ld map");

    std::istringstream two{
      "20079780 20079780       30     1                 uc_log::Detail::LossMembers<A, L, "
      "2u>::lossLedger\n"
      "200797b0 200797b0       30     1                 uc_log::Detail::LossMembers<B, L, "
      "2u>::lossLedger\n"};
    CHECK(!uc_log::printer::findLossLedger(uc_log::printer::MapSymbols::parse(two), count)
            && count == 2,
          "two ledgers: none read, both counted");

    // GNU ld: the copy --gc-sections dropped is listed at 0 under "Discarded input sections" - no ledger
    std::istringstream discarded{
      "Discarded input sections\n"
      " .bss._ZN6uc_log6Detail11LossMembersINS_1BELj2EE10lossLedgerE\n"
      "                0x00000000       0x30 /tmp/cc.ltrans0.ltrans.o\n"
      "Memory Configuration\n"
      "Linker script and memory map\n"};
    CHECK(!uc_log::printer::findLossLedger(uc_log::printer::MapSymbols::parse(discarded), count)
            && count == 0,
          "a discarded ledger at 0 is none");

    std::istringstream none{
      "20079440 20079440       48     4                 uc_log::X::rttControlBlock\n"};
    CHECK(!uc_log::printer::findLossLedger(uc_log::printer::MapSymbols::parse(none), count)
            && count == 0,
          "a firmware that does not count");
}
}   // namespace

int main(int    argc,
         char** argv) {
    return uc_log::test::run(argc,
                             argv,
                             {
                               {"lostRecord", lostRecord},
                               {    "ledger",     ledger},
                               {      "maps",       maps},
    });
}
