// The stress stream's host side, without a board:
//   1. every shape of uc_log/stress/Records.hpp, serialized by remote_fmt's Printer and decoded by uc_log's RttChannel
//      (the printer's own frame extraction) in pieces of every size, is exactly the text the checker expects
//   2. the checker passes a clean stream with announced losses and catches each kind of anomaly it names
//   3. a measurement, not a pass/fail: how often one damaged frame decodes as a VALID frame with other text
#include "remote_fmt/parser.hpp"
#include "remote_fmt/remote_fmt.hpp"
#include "remote_fmt/wire.hpp"
#include "support/Check.hpp"
#include "support/VectorBackend.hpp"
#include "uc_log/printer/RttChannel.hpp"
#include "uc_log/stress/LogStressCheck.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

using namespace sc::literals;

// CRC-8/AUTOSAR's check value (the catalogue of parametrised CRC algorithms): "123456789" -> 0xDF
// every anomaly kind has a name of its own (Checker::kindName is a switch over the enum: a kind left out does not
// compile; an empty or a repeated name fails here)
static_assert([] {
    using Kind           = uc_log::stress::Checker::Kind;
    constexpr auto kinds = static_cast<std::size_t>(Kind::count);
    for(std::size_t a = 0; a != kinds; ++a) {
        auto const name = uc_log::stress::Checker::kindName(static_cast<Kind>(a));
        if(name.empty()) { return false; }
        for(std::size_t b = 0; b != a; ++b) {
            if(uc_log::stress::Checker::kindName(static_cast<Kind>(b)) == name) { return false; }
        }
    }
    return true;
}());

static_assert([] {
    constexpr std::string_view check{"123456789"};
    std::uint8_t               crc = remote_fmt::protocol::crcInit;
    for(char const c : check) {
        crc = remote_fmt::protocol::crcStep(crc, static_cast<std::byte>(c));
    }
    return remote_fmt::protocol::crcFinal(crc);
}() == 0xDF);

namespace {

using uc_log::test::VectorBackend;

std::unordered_map<std::uint16_t,
                   std::string> const&
emptyCatalog() {
    static auto const& catalog = *new std::unordered_map<std::uint16_t, std::string>{};
    return catalog;
}

// one record as the firmware's Printer writes it (inline format string: the host has no catalog here)
std::vector<std::byte> serialize(unsigned      p,
                                 std::uint32_t b,
                                 std::uint32_t s) {
    remote_fmt::Printer<VectorBackend> printer{};
    auto const                         v = uc_log::stress::values(p, b, s);
    switch(s % uc_log::stress::numShapes) {
#define LS_SERIALIZE(shape, fmtString, ...)                        \
    case shape: printer.print(fmtString##_sc, __VA_ARGS__); break;
        UC_LOG_STRESS_SHAPES(LS_SERIALIZE)
#undef LS_SERIALIZE
    case 10:
        // the metric's marker is uc_log's (metric.hpp); on the wire it is part of the format string
        printer.print("LS|{}|{}|{}|m|@METRIC(ls::value[u]={})"_sc,
                      p,
                      b,
                      s,
                      uc_log::stress::metricValue(v));
        break;
    default: break;
    }
    return printer.getComBackend().memory;
}

std::uint32_t rng = 0x1234'5678U;

std::uint32_t next() {
    rng ^= rng << 13U;
    rng ^= rng >> 17U;
    rng ^= rng << 5U;
    return rng;
}

// 1. the encoder, the printer's frame extraction and the checker agree on every shape
void roundTrip() {
    std::vector<std::byte>   stream;
    std::vector<std::string> expected;
    for(std::uint32_t s = 0; s < 3000; ++s) {
        unsigned const p = s % uc_log::stress::numProducers;
        auto const     f = serialize(p, s % 3, s);
        stream.insert(stream.end(), f.begin(), f.end());
        expected.push_back(uc_log::stress::expectedText(p, s % 3, s));
    }

    uc_log::printer::RttChannel channel;
    channel.frameCheck = REMOTE_FMT_FRAME_CHECK != 0 ? remote_fmt::FrameCheck::required
                                                     : remote_fmt::FrameCheck::none;
    std::vector<std::string> got;
    std::vector<std::string> errors;
    std::size_t              pos = 0;
    while(pos < stream.size()) {
        std::size_t const piece = std::min<std::size_t>(1 + next() % 97, stream.size() - pos);
        channel.append(std::span{stream}.subspan(pos, piece));
        pos += piece;
        channel.drain([&](std::size_t, std::string const& m, auto) { got.push_back(m); },
                      0,
                      emptyCatalog(),
                      [&](std::string_view e) { errors.emplace_back(e); },
                      true,
                      false,
                      false);
    }
    CHECKF(errors.empty(),
           "%zu decoder errors, first: %s",
           errors.size(),
           errors.empty() ? "" : errors[0].c_str());
    CHECKF(got.size() == expected.size(), "%zu decoded, %zu written", got.size(), expected.size());
    std::size_t wrong = 0;
    for(std::size_t i = 0; i < std::min(got.size(), expected.size()); ++i) {
        if(got[i] != expected[i]) {
            if(wrong++ < 5) {
                CHECKF(false,
                       "record %zu: got '%s' expected '%s'",
                       i,
                       got[i].c_str(),
                       expected[i].c_str());
            }
        }
    }
    CHECKF(wrong == 0, "%zu records differ", wrong);
}

uc_log::stress::Row row(unsigned           channel,
                        std::string const& message,
                        std::string_view   module = "") {
    return {channel, message, module};
}

// the lost-record line as the firmware writes it: "⚠" with the catalog, "!" in an inline string (detail/LostRecord.hpp)
std::string lost(std::uint64_t    n,
                 std::string_view sign = "⚠") {
    return fmt::format("{} {} log records lost on this channel (ring full, or no debugger)",
                       sign,
                       n);
}

// 2. the checker: clean, then one anomaly each
void checker() {
    using K = uc_log::stress::Checker::Kind;
    // the loss announced with either sign: an image with the catalog and one without
    for(std::string_view const sign : {std::string_view{"⚠"}, std::string_view{"!"}}) {
        uc_log::stress::Checker  c;
        std::vector<std::string> keep;   // the rows hold views
        auto                     feed = [&](unsigned ch, std::string m, std::string_view mod = "") {
            keep.push_back(std::move(m));
            c.row(row(ch, keep.back(), mod));
        };
        feed(0, "LS|BOOT|0|6 producers|12 shapes");
        for(std::uint32_t s = 0; s < 50; ++s) {
            for(unsigned p = 0; p < uc_log::stress::numProducers; ++p) {
                if(p == 1 && s >= 10 && s < 15) { continue; }   // lost on channel 1 ...
                if(p == 1 && s == 15) {
                    feed(1, lost(5, sign), "uc_log");
                }   // ... and announced before its next record
                feed(uc_log::stress::channelOf[p], uc_log::stress::expectedText(p, 0, s));
            }
        }
        feed(1, "LS|SYNC|1|0");
        for(unsigned p = 0; p < uc_log::stress::numProducers; ++p) {
            feed(0, fmt::format("LS|TOTAL|{}|0|50", p));
        }
        c.status(
          "2000-01-01T00:00:00.000Z [error] channel 1: the target dropped 5 log records before "
          "0.130 s");
        CHECKF(c.anomalies() == 0,
               "clean stream (sign %.*s): %s",
               static_cast<int>(sign.size()),
               sign.data(),
               c.report().c_str());
        CHECKF(c.report().contains("accounted exactly 1"), "accounting: %s", c.report().c_str());
    }

    auto one = [&](auto&& build, K kind, char const* what) {
        uc_log::stress::Checker  c;
        std::vector<std::string> keep;
        keep.reserve(1000);
        auto feed = [&](unsigned ch, std::string m, std::string_view mod = "") {
            keep.push_back(std::move(m));
            c.row(row(ch, keep.back(), mod));
        };
        build(feed, c);
        CHECKF(c.count(kind) >= 1, "%s not caught: %s", what, c.report().c_str());
    };

    one(
      [](auto& feed, auto&) {
          feed(0, "LS|BOOT|0|x");
          auto t = uc_log::stress::expectedText(0, 0, 0);
          t[t.size() - 1] ^= 1;
          feed(0, t);
      },
      K::wrongText,
      "a changed character");
    one(
      [](auto& feed, auto&) {
          feed(0, "LS|BOOT|0|x");
          feed(0, uc_log::stress::expectedText(0, 0, 0));
          feed(0, uc_log::stress::expectedText(0, 0, 0));
      },
      K::duplicate,
      "a duplicate");
    one(
      [](auto& feed, auto&) {
          feed(0, "LS|BOOT|0|x");
          feed(0, uc_log::stress::expectedText(0, 0, 5));
          feed(0, uc_log::stress::expectedText(0, 0, 3));
      },
      K::reorder,
      "a reorder");
    one(
      [](auto& feed, auto&) {
          feed(0, "LS|BOOT|0|x");
          feed(0, uc_log::stress::expectedText(0, 0, 0));
          feed(0, uc_log::stress::expectedText(0, 0, 2));
      },
      K::unannounced,
      "an unannounced gap");
    one(
      [](auto& feed, auto&) {
          feed(0, "LS|BOOT|0|x");
          feed(0, "LS|BOOT|1|x");
          feed(0, uc_log::stress::expectedText(0, 0, 9));
      },
      K::staleBoot,
      "a record of an old boot");
    one(
      [](auto& feed, auto&) {
          feed(0, "LS|BOOT|0|x");
          feed(0, uc_log::stress::expectedText(0, 0, 0));
          for(unsigned p = 0; p < uc_log::stress::numProducers; ++p) {
              feed(0, fmt::format("LS|TOTAL|{}|0|{}", p, p == 0 ? 2 : 0));
          }
      },
      K::accounting,
      "a tail lost without a word");
    one(
      [](auto& feed, auto&) {
          feed(0, "LS|BOOT|0|x");
          feed(0, "LS|BOOT|2|x");
      },
      K::bootGap,
      "a skipped boot");
    {   // the same number twice: said as such (a boot that logged and was not counted), not as a gap of 65 535
        uc_log::stress::Checker  c;
        std::vector<std::string> keep;
        keep.reserve(4);
        auto feed = [&](unsigned ch, std::string m, std::string_view mod = "") {
            keep.push_back(std::move(m));
            c.row(row(ch, keep.back(), mod));
        };
        feed(0, "LS|BOOT|5|x");
        feed(0, "LS|BOOT|5|x");
        CHECKF(c.count(K::bootGap) == 1 && c.report().contains("boot 5 twice"),
               "the same boot number twice: %s",
               c.report().c_str());
    }
    one(
      [](auto& feed, auto&) {
          feed(0, "LS|BOOT|5|x");
          feed(0, "LS|BOOT|0|x");
      },
      K::bootGap,
      "a count that went back to 0 (no flash exception: the count survives flashes)");
    {   // the printer's download wrote over RAM: the count starts again, the next number continues nothing
        uc_log::stress::Checker  c;
        std::vector<std::string> keep;
        keep.reserve(4);
        auto feed = [&](unsigned ch, std::string m, std::string_view mod = "") {
            keep.push_back(std::move(m));
            c.row(row(ch, keep.back(), mod));
        };
        feed(0, "LS|BOOT|9723|x");
        feed(0xFFFF,
             "⚠ the boot count starts again: the printer's download wrote over the target's RAM",
             "uc_log");
        feed(0, "LS|BOOT|51938|x");
        feed(0, "LS|BOOT|51939|x");
        CHECKF(c.count(K::bootGap) == 0, "a restart row: no gap across it, %s", c.report().c_str());
    }
    {   // a restart for another cause (a probe's freeing of a stuck bus): the same, known by the row's start
        uc_log::stress::Checker  c;
        std::vector<std::string> keep;
        keep.reserve(4);
        auto feed = [&](unsigned ch, std::string m, std::string_view mod = "") {
            keep.push_back(std::move(m));
            c.row(row(ch, keep.back(), mod));
        };
        feed(0, "LS|BOOT|9723|x");
        feed(
          0xFFFF,
          "⚠ the boot count starts again: the target's RAM was not kept: the probe reset the chip "
          "to free its stuck bus (a debug reset)",
          "uc_log");
        feed(0, "LS|BOOT|51938|x");
        feed(0, "LS|BOOT|51939|x");
        CHECKF(c.count(K::bootGap) == 0,
               "a restart row of another cause: no gap across it, %s",
               c.report().c_str());
    }
    {   // across the count's 16-bit wrap
        uc_log::stress::Checker  c;
        std::vector<std::string> keep;
        keep.reserve(4);
        auto feed = [&](unsigned ch, std::string m, std::string_view mod = "") {
            keep.push_back(std::move(m));
            c.row(row(ch, keep.back(), mod));
        };
        feed(0, "LS|BOOT|65535|x");
        feed(0, "LS|BOOT|0|x");
        CHECKF(c.count(K::bootGap) == 0, "65535 then 0: the next boot, %s", c.report().c_str());
    }
    // the printer's count of boots that passed unread: a gap of exactly that many is a loss that was said
    one(
      [](auto& feed, auto&) {
          feed(0, "LS|BOOT|3|x");
          feed(0xFFFF, "⚠ 1 boot passed unread (boots that logged 3 -> 4)", "uc_log");
          feed(0, "LS|BOOT|6|x");
      },
      K::bootGap,
      "a gap of two where the printer said one");
    one(
      [](auto& feed, auto&) {
          feed(0, "LS|BOOT|3|x");
          feed(0xFFFF, "⚠ 1 boot passed unread (boots that logged 3 -> 4)", "uc_log");
          feed(0, "LS|BOOT|4|x");
      },
      K::bootGap,
      "unread boots said where the boot numbers show none");
    {
        uc_log::stress::Checker  c;
        std::vector<std::string> keep;
        auto                     feed = [&](unsigned ch, std::string m, std::string_view mod = "") {
            keep.push_back(std::move(m));
            c.row(row(ch, keep.back(), mod));
        };
        keep.reserve(20);
        feed(0, "LS|BOOT|3|x");
        feed(0xFFFF, "⚠ 2 boots passed unread (boots that logged 3 -> 5)", "uc_log");
        // (a printer killed behind saying it, and the next one)
        feed(0xFFFF, "⚠ 2 boots passed unread (boots that logged 3 -> 5)", "uc_log");
        feed(0, "LS|BOOT|6|x");
        CHECKF(c.count(K::bootGap) == 0 && c.report().contains("said by the printer) 2"),
               "a gap the printer counted exactly is no anomaly, and the report counts it: %s",
               c.report().c_str());
        feed(0, "LS|BOOT|65534|x");
        auto const before = c.count(K::bootGap);
        feed(0xFFFF, "⚠ 2 boots passed unread (boots that logged 65534 -> 0)", "uc_log");
        feed(0, "LS|BOOT|1|x");
        CHECKF(c.count(K::bootGap) == before, "across the count's wrap: %s", c.report().c_str());
        feed(0xFFFF, "⚠ 2 boots passed unread (boots that logged 1 -> 3)", "uc_log");
        feed(0xFFFF, "⚠ the boot count starts again: why", "uc_log");
        feed(0, "LS|BOOT|1|x");
        feed(0, "LS|BOOT|2|x");
        CHECKF(c.count(K::bootGap) == before, "not across a restart: %s", c.report().c_str());
    }
    one(
      [](auto& feed, auto&) {
          feed(0, "LS|BOOT|0|x");
          auto t = uc_log::stress::expectedText(0, 0, 0);
          feed(0, t.substr(0, 9));
      },
      K::wrongText,
      "a torn record");
    one(
      [](auto& feed, auto&) {
          feed(0, "LS|BOOT|0|x");
          feed(0, "LS|zz|0|0|a|1");
      },
      K::unparsed,
      "a garbled record");
    one([](auto&,
           auto& c) { c.status("[error] channel 0 resync: dropped 12 bytes of 1 stuck frame"); },
        K::printer,
        "a printer resync");
}

// 2b. a loss the TOTAL line carries: producer 0 lost its last records, so the ring's next record - the one that
//     reports the loss - is TOTAL|0 itself: an accounting failure with exactly the records the row right before
//     TOTAL|0 announced. The announcement is the boot's, not the next boot's; a tail lost without one is still
//     caught.
void lossBeforeTheTotal() {
    using K = uc_log::stress::Checker::Kind;
    for(bool const announced : {true, false}) {
        uc_log::stress::Checker  c;
        std::vector<std::string> keep;
        keep.reserve(400);
        auto feed = [&](unsigned ch, std::string m, std::string_view mod = "") {
            keep.push_back(std::move(m));
            c.row(row(ch, keep.back(), mod));
        };
        feed(0, "LS|BOOT|0|6 producers|12 shapes");
        for(std::uint32_t s = 0; s < 50; ++s) {
            for(unsigned p = 0; p < uc_log::stress::numProducers; ++p) {
                if(p == 0 && s >= 41) { continue; }   // producer 0's last 9 records: lost
                feed(uc_log::stress::channelOf[p], uc_log::stress::expectedText(p, 0, s));
            }
        }
        for(unsigned p = 1; p < uc_log::stress::numProducers; ++p) {
            feed(uc_log::stress::channelOf[p], fmt::format("LS|SYNC|{}|0", p));
        }
        if(announced) { feed(0, lost(9), "uc_log"); }
        for(unsigned p = 0; p < uc_log::stress::numProducers; ++p) {
            feed(0, fmt::format("LS|TOTAL|{}|0|50", p));
        }
        feed(0, "LS|QUIET|0");
        feed(0, "LS|BOOT|1|6 producers|12 shapes");   // the next boot: the 9 must not land there
        // the 9 are missing too: no record of producer 0 came behind them, the TOTAL line is what shows them (the
        // summary counted only the holes between two records and so said fewer missing than were announced)
        CHECKF(c.report().contains("missing 9 (announced "),
               "the tail before TOTAL counts as missing: %s",
               c.report().c_str());
        if(announced) {
            CHECKF(c.anomalies() == 0 && c.report().contains("accounted exactly 1"),
                   "a loss announced right before TOTAL belongs to the boot: %s",
                   c.report().c_str());
        } else {
            CHECKF(c.count(K::accounting) == 1,
                   "a tail lost without a word is still caught: %s",
                   c.report().c_str());
        }
    }
}

// 2c. a loss announced and then the reset: the record behind the announcement went with it, so no record shows the
//     lost numbers and they cannot be counted missing. The report says how many of the announced are such, so missing
//     plus those is the announced total.
void lossAnnouncedBeforeAReset() {
    uc_log::stress::Checker  c;
    std::vector<std::string> keep;
    keep.reserve(400);
    auto feed = [&](unsigned ch, std::string m, std::string_view mod = "") {
        keep.push_back(std::move(m));
        c.row(row(ch, keep.back(), mod));
    };
    feed(0, "LS|BOOT|0|6 producers|12 shapes");
    for(std::uint32_t s = 0; s < 20; ++s) {
        for(unsigned p = 0; p < uc_log::stress::numProducers; ++p) {
            if(p == 1 && s >= 10 && s < 13) { continue; }
            if(p == 1 && s == 13) { feed(1, lost(3), "uc_log"); }
            feed(uc_log::stress::channelOf[p], uc_log::stress::expectedText(p, 0, s));
        }
    }
    feed(1, lost(7), "uc_log");   // producer 1's records 20..26 lost, then the reset took record 27
    feed(0, "LS|BOOT|1|6 producers|12 shapes");
    feed(0, uc_log::stress::expectedText(0, 1, 0));
    CHECKF(c.anomalies() == 0, "nothing unannounced: %s", c.report().c_str());
    CHECKF(c.report().contains("missing 3 (announced 10)")
             && c.report().contains(
               "behind a boot's last record (its next record went with the reset): 7"),
           "missing 3 + 7 behind the last record = announced 10: %s",
           c.report().c_str());
}

// 2d. tails at TOTAL across a quiet phase (the next flood numbers on): counted once; a producer none of whose records
//     came is missing whole in a boot seen from its BOOT line, and unknown in a boot the files begin inside
void tailsAtTotals() {
    auto run = [](bool fromBoot) {
        uc_log::stress::Checker  c;
        std::vector<std::string> keep;
        keep.reserve(400);
        auto feed = [&](unsigned ch, std::string m, std::string_view mod = "") {
            keep.push_back(std::move(m));
            c.row(row(ch, keep.back(), mod));
        };
        if(fromBoot) { feed(0, "LS|BOOT|0|6 producers|12 shapes"); }
        auto const silent = 4U;   // producer 4 sends nothing at all
        auto       phase  = [&](std::uint32_t from, std::uint32_t to) {
            for(std::uint32_t s = from; s < to; ++s) {
                for(unsigned p = 0; p < uc_log::stress::numProducers; ++p) {
                    if(p == silent || (p == 0 && s + 2 >= to)) {
                        continue;
                    }   // producer 0's last two lost
                    feed(uc_log::stress::channelOf[p], uc_log::stress::expectedText(p, 0, s));
                }
            }
            feed(uc_log::stress::channelOf[silent], lost(to - from));
            feed(0, lost(2), "uc_log");
            for(unsigned p = 0; p < uc_log::stress::numProducers; ++p) {
                feed(0, fmt::format("LS|TOTAL|{}|0|{}", p, to));
            }
            feed(0, "LS|QUIET|0");
        };
        phase(0, 10);
        phase(10, 20);
        return c.report();
    };
    auto const whole = run(true);
    CHECKF(whole.contains("missing 24 (announced"),
           "2 + 2 tails of producer 0 and 20 of the silent producer, each counted once: %s",
           whole.c_str());
    CHECKF(!whole.contains("behind a boot's last record"),
           "no announcement behind a last record without a reset: %s",
           whole.c_str());
    auto const inside = run(false);
    CHECKF(inside.contains("missing 4 (announced"),
           "a boot the files begin inside: the silent producer's records are unknown: %s",
           inside.c_str());
}

// 2e. a hole the printer said (the printer before it was killed with more than its journal could hold): one a channel
//     for each message, no more records than its bytes can be; any other hole is as unannounced as before
void holeSaidByThePrinter() {
    using K        = uc_log::stress::Checker::Kind;
    auto const run = [](unsigned holes, unsigned records, std::vector<std::string> const& said) {
        uc_log::stress::Checker  c;
        std::vector<std::string> keep;
        keep.reserve(400);
        auto feed = [&](unsigned ch, std::string m) {
            keep.push_back(std::move(m));
            c.row(row(ch, keep.back()));
        };
        feed(0, "LS|BOOT|0|6 producers|12 shapes");
        std::uint32_t s{};
        feed(0, uc_log::stress::expectedText(0, 0, s));
        for(unsigned hole = 0; hole != holes; ++hole) {
            s += records + 1;
            feed(0, uc_log::stress::expectedText(0, 0, s));
        }
        for(auto const& line : said) { c.status(line); }
        return std::pair{c.count(K::unannounced), c.anomalies()};
    };
    auto const message = [](unsigned bytes) {
        return fmt::format(
          "2000-01-01T00:00:00.000Z [error] ⚠ the printer before this one ended without writing {} "
          "bytes of the probe's stream it had received (it was killed)",
          bytes);
    };
    using Counts = std::pair<std::size_t, std::size_t>;
    CHECK(run(1, 10, {}) == Counts(1, 1), "a hole nobody said");
    CHECK(run(1, 10, {message(70)}) == Counts(0, 0), "said, with room for its records");
    CHECK(run(1, 10, {message(69)}) == Counts(1, 1), "said, but fewer bytes than its records are");
    CHECK(run(2, 10, {message(7000)}) == Counts(1, 1), "one message is one hole of a channel");
    CHECK(run(2, 10, {message(7000), message(7000)}) == Counts(0, 0), "two are two");
    CHECK(run(1, 10, {message(7000), message(7000)}) == Counts(0, 0), "a hole is credited once");
}

// 3. one damaged frame in a stream of good ones: does the decoder hand out a VALID frame with other text? (no
//    checksum in the protocol: the frame's own structure is the only check)
void damagedFrames() {
    std::size_t tries         = 0;
    std::size_t acceptedWrong = 0;
    std::size_t dropped       = 0;
    for(std::uint32_t t = 0; t < 20000; ++t) {
        unsigned const    p    = t % uc_log::stress::numProducers;
        auto              f    = serialize(p, 0, t);
        std::string const want = uc_log::stress::expectedText(p, 0, t);
        // damage: one byte flipped, or a run of 1..8 bytes cut out (a torn piece), never the markers' positions alone
        std::size_t const at = 1 + next() % (f.size() - 2);
        if(t % 2 == 0) {
            f[at] ^= static_cast<std::byte>(1U << (next() % 8U));
        } else {
            std::size_t const n = std::min<std::size_t>(1 + next() % 8, f.size() - 1 - at);
            f.erase(f.begin() + static_cast<std::ptrdiff_t>(at),
                    f.begin() + static_cast<std::ptrdiff_t>(at + n));
        }
        // a good frame behind it: the damaged one may swallow it
        auto const nextFrame = serialize((p + 1) % uc_log::stress::numProducers, 0, t + 1);
        f.insert(f.end(), nextFrame.begin(), nextFrame.end());
        uc_log::printer::RttChannel channel;
        channel.append(f);
        std::vector<std::string> got;
        channel.drain([&](std::size_t, std::string const& m, auto) { got.push_back(m); },
                      0,
                      emptyCatalog(),
                      [](std::string_view) {},
                      true,
                      false,
                      false);
        ++tries;
        std::string const wantNext
          = uc_log::stress::expectedText((p + 1) % uc_log::stress::numProducers, 0, t + 1);
        for(auto const& g : got) {
            if(g != want && g != wantNext) { ++acceptedWrong; }
        }
        if(got.empty() || got.back() != wantNext) { ++dropped; }
    }
    if constexpr(REMOTE_FMT_FRAME_CHECK != 0) {
        // what is left is the CRC-8's 1 in 256 of the damage the frame's structure let through
        CHECKF(acceptedWrong * 200 < tries,
               "with the frame check, %zu of %zu damaged frames still decoded",
               acceptedWrong,
               tries);
    }
    std::printf(
      "damaged frames (%s): %zu tries, %zu decoded as a valid frame with wrong text (%.2f %%), the "
      "good frame "
      "behind lost or late in %zu\n",
      REMOTE_FMT_FRAME_CHECK != 0 ? "frame check" : "no frame check",
      tries,
      acceptedWrong,
      100.0 * static_cast<double>(acceptedWrong) / static_cast<double>(tries),
      dropped);
}

// the other kind of frame than the catalog says: refused, said, never decoded
void wrongKindRefused() {
    std::vector<std::byte> stream;
    for(std::uint32_t s = 0; s < 50; ++s) {
        auto f = serialize(s % uc_log::stress::numProducers, 0, s);
        stream.insert(stream.end(), f.begin(), f.end());
    }
    for(auto const expect : {remote_fmt::FrameCheck::required, remote_fmt::FrameCheck::none}) {
        bool const mine
          = (expect == remote_fmt::FrameCheck::required) == (REMOTE_FMT_FRAME_CHECK != 0);
        uc_log::printer::RttChannel channel;
        channel.frameCheck = expect;
        channel.append(stream);
        std::size_t              decoded = 0;
        std::vector<std::string> errors;
        channel.drain([&](std::size_t, std::string const&, auto) { ++decoded; },
                      0,
                      emptyCatalog(),
                      [&](std::string_view e) { errors.emplace_back(e); },
                      false,
                      false,
                      false);
        if(mine) {
            CHECKF(decoded == 50 && errors.empty(),
                   "the image's own kind: all 50 decoded (%zu, %zu errors)",
                   decoded,
                   errors.size());
        } else {
            bool const said
              = std::ranges::any_of(errors, [](auto const& e) { return e.contains("refused"); });
            CHECKF(decoded == 0, "the other kind: none decoded (%zu)", decoded);
            CHECKF(said, "the other kind: refused with a word");
        }
    }
}
}   // namespace

int main(int    argc,
         char** argv) {
    return uc_log::test::run(argc,
                             argv,
                             {
                               {         "wrongKindRefused",          wrongKindRefused},
                               {                "roundTrip",                 roundTrip},
                               {                  "checker",                   checker},
                               {       "lossBeforeTheTotal",        lossBeforeTheTotal},
                               {"lossAnnouncedBeforeAReset", lossAnnouncedBeforeAReset},
                               {            "tailsAtTotals",             tailsAtTotals},
                               {     "holeSaidByThePrinter",      holeSaidByThePrinter},
                               {            "damagedFrames",             damagedFrames},
    });
}
