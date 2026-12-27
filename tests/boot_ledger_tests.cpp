// printer/BootLedger.hpp: the boots nobody read, counted exactly by the image's count of boots that logged (16 bits) -
// also when starts that never logged (a park before main) move the RTT epoch; a count found at another address is
// unknown, never 0.
#include "support/Check.hpp"
#include "uc_log/detail/RttEpoch.hpp"
#include "uc_log/printer/BootLedger.hpp"

#include <cstdint>
#include <cstdio>
#include <variant>

namespace {

using uc_log::printer::BootLedger;

std::uint32_t unread(BootLedger::Verdict const& v) {
    auto const* u = std::get_if<BootLedger::Unread>(&v);
    return u != nullptr ? u->boots : 0U;
}

bool nothing(BootLedger::Verdict const& v) { return std::holds_alternative<std::monostate>(v); }

constexpr std::uint32_t address = 0x2000'0100;

// The mark of the boot a case reads (the low half of its RTT epoch): each boot its own - its count, here.
constexpr BootLedger::Mark mark(std::uint32_t count) {
    return static_cast<BootLedger::Mark>(count);
}

void cases() {
    {   // (a) boot 7 read; boot 8 never logged (parked before main: the epoch moved, the count did not); a flash
        BootLedger l;
        l.start(address, 7, mark(7));
        CHECK(nothing(l.bytesRead(7, mark(7), mark(7))), "(a) the boot read is no unread one");
        CHECK(nothing(l.replacing(address, 7, mark(7))),
              "(a) a start that never logged, then a flash: nothing unread");
    }
    {   // (b) boot 7 read; boot 8 logged and nobody read it; boot 9 read
        BootLedger l;
        l.start(address, 7, mark(7));
        static_cast<void>(l.bytesRead(7, mark(7), mark(7)));
        auto const  v = l.bytesRead(9, mark(9), mark(9));
        auto const* u = std::get_if<BootLedger::Unread>(&v);
        CHECK(u != nullptr && u->boots == 1 && u->from == 7 && u->to == 8 && !u->replacing,
              "(b) exactly 1, 7 -> 8");
    }
    {   // (c) boot 7 read; one start parked before main, one that logged (count 8); a flash
        BootLedger l;
        l.start(address, 7, mark(7));
        static_cast<void>(l.bytesRead(7, mark(7), mark(7)));
        CHECK(unread(l.replacing(address, 8, mark(8))) == 1, "(c) exactly 1 of the two starts");
        CHECK(nothing(l.replacing(address, 8, mark(8))),
              "(c) settled: a second look counts nothing again");
    }
    {   // the printer's first session: boots before it are not its; the current boot counted before or after the start
        BootLedger l;
        l.start(address, 40, mark(40));
        CHECK(nothing(l.bytesRead(41, mark(41), mark(41))),
              "a boot that logged after the session started is the read one");
        BootLedger m;
        m.start(address, 41, mark(41));
        CHECK(nothing(m.bytesRead(41, mark(41), mark(41))),
              "a boot that logged before the session started is the read one");
    }
    {   // a firmware without a boot report that logs: its first record counted the boot; one boot lost in between
        BootLedger l;
        l.start(address, 20, mark(20));
        static_cast<void>(l.bytesRead(20, mark(20), mark(20)));
        CHECK(unread(l.bytesRead(22, mark(22), mark(22))) == 1,
              "a firmware with no boot report: one lost boot is exactly 1");
    }
    {   // a second session on the same boot (the printer restarted): the same epoch, nothing new
        BootLedger l;
        l.start(address, 7, mark(7));
        static_cast<void>(l.bytesRead(7, mark(7), mark(7)));
        CHECK(nothing(l.bytesRead(7, mark(7), mark(7))), "the same boot read again: nothing");
        CHECK(unread(l.replacing(address, 8, mark(8))) == 1,
              "and the next boot that logged, unread, still counts");
    }
    {   // a count that went back on a later boot, or jumped beyond counting: said, no number
        BootLedger l;
        l.start(address, 50, mark(50));
        static_cast<void>(l.bytesRead(50, mark(50), mark(50)));
        CHECK(std::holds_alternative<BootLedger::Uncountable>(l.bytesRead(3, mark(51), mark(51))),
              "a count that went back");
        CHECK(std::holds_alternative<BootLedger::Uncountable>(
                l.replacing(address,
                            static_cast<BootLedger::Count>(3 + BootLedger::maxCountableBoots + 2),
                            mark(1))),
              "a jump beyond counting");
    }
    {   // the count at another address (an image of another layout): unknown, never 0 - at a session start, and before a
        // flash whose files already describe the other image
        BootLedger l;
        l.start(address, 7, mark(7));
        static_cast<void>(l.bytesRead(7, mark(7), mark(7)));
        CHECK(std::holds_alternative<BootLedger::Uncountable>(l.start(address + 0x40, 3, mark(3))),
              "a moved count at a start");
        BootLedger m;
        m.start(address, 7, mark(7));
        static_cast<void>(m.bytesRead(7, mark(7), mark(7)));
        CHECK(
          std::holds_alternative<BootLedger::Uncountable>(m.replacing(address + 0x40, 9, mark(9))),
          "a moved count before a flash");
    }
    {   // a session read boot 9453's first bytes, then a probe failure dropped them - no line of it: not read after all,
        // and the printer's flash after more loop boots counts it
        BootLedger l;
        l.start(address, 9447, mark(9447));
        static_cast<void>(l.bytesRead(9447, mark(9447), mark(9447)));
        CHECK(unread(l.replacing(address, 9452, mark(9452))) == 5,
              "boots 9448..9452 replaced unread");
        CHECK(nothing(l.bytesRead(9453, mark(9453), mark(9453))), "boot 9453's first bytes");
        l.notRead(9453);
        CHECK(unread(l.replacing(address, 9456, mark(9456))) == 4,
              "9453 not read after all: 9453..9456 unread, 4");
    }
    {   // the printer's own download wrote over RAM (the count read 9723 before, 51937 after): counting starts again - no
        // "unknown", no number, and the boots after it are counted from the new value
        BootLedger l;
        l.start(address, 9720, mark(9720));
        static_cast<void>(l.bytesRead(9720, mark(9720), mark(9720)));
        CHECK(unread(l.replacing(address, 9723, mark(9723))) == 3, "before the flash: 3 unread");
        l.restart();
        CHECK(nothing(l.start(address, 51937, mark(51937))),
              "after the download: a new baseline, nothing said");
        CHECK(nothing(l.bytesRead(51938, mark(51938), mark(51938))),
              "the new image's first boot read");
        CHECK(unread(l.bytesRead(51941, mark(51941), mark(51941))) == 2,
              "and counted on from there");
    }
    {   // notRead of another boot than the one settled as read changes nothing
        BootLedger l;
        l.start(address, 7, mark(7));
        static_cast<void>(l.bytesRead(8, mark(8), mark(8)));
        l.notRead(5);
        CHECK(unread(l.bytesRead(10, mark(10), mark(10))) == 1, "only boot 9 unread");
    }
    {   // across the counter's wrap
        BootLedger l;
        l.start(address, 0xFFFEU, mark(0xFFFEU));
        static_cast<void>(l.bytesRead(0xFFFEU, mark(0xFFFEU), mark(0xFFFEU)));
        CHECK(unread(l.bytesRead(1, mark(1), mark(1))) == 2, "two boots across the wrap");
    }
}

// A boot's bytes handed out late (a debug probe that read on for the printer while it was away, or in a reset's pause):
// the count read with them is a later boot's then. Settled by the read boot's own count (reader/BootCount.hpp knows it
// from the words as its session began): taken as the bytes' count, the count read then said "1 boot passed unread"
// behind a debugger reset with every line there; guessed from it, real unread boots went unsaid while every read was
// late.
void lateBoots() {
    auto const read = [](BootLedger& l, std::uint32_t own) {
        return l.bytesRead(static_cast<BootLedger::Count>(own), mark(own));
    };
    {   // boot 7 read; boots 8 and 9 handed out late (the target at 11 already)
        BootLedger l;
        l.start(address, 7, mark(7));
        static_cast<void>(read(l, 7));
        CHECK(nothing(read(l, 7)), "the read boot's tail again: nothing");
        CHECK(nothing(read(l, 8)), "boot 8, late: read, not unread");
        CHECK(nothing(read(l, 9)), "boot 9, late: read");
        CHECK(nothing(read(l, 8)),
              "boot 8 again behind boot 9 (a connection cut in the backlog): nothing");
        CHECK(unread(read(l, 11)) == 1, "and boot 10, never handed out, is unread");
        CHECK(nothing(read(l, 11)), "boot 11 again: nothing");
    }
    {   // a crash loop the printer gets every third boot of, each handed out late (the count two boots further): the
        // two boots in between are said at once, every time, from and to exact
        BootLedger l;
        l.start(address, 10, mark(10));
        static_cast<void>(read(l, 10));
        std::uint32_t said{};
        bool          exact{true};
        for(std::uint32_t own = 13; own < 10 + (3 * 200); own += 3) {
            auto const  v = read(l, own);
            auto const* u = std::get_if<BootLedger::Unread>(&v);
            exact
              = exact && u != nullptr && u->boots == 2 && u->from == own - 3 && u->to == own - 1;
            said += unread(v);
        }
        CHECK(exact && said == 2 * 199,
              "every two unread boots said as the next read boot comes, 10 -> 12, ...");
    }
    {   // the printer starts behind kept boots: those before its start, and the start's boot, are not its
        BootLedger l;
        l.start(address, 9, mark(9));
        CHECK(nothing(read(l, 8)), "a boot before the start, late: nothing");
        CHECK(nothing(read(l, 9)), "the start's boot, late: nothing");
        CHECK(unread(read(l, 11)) == 1,
              "boot 10 never handed out: unread - the start's boot not counted twice");
    }
    {   // the printer's reset settles the boots up to the one it replaces (8 and 9, unread then); bytes of them handed
        // out late after it
        BootLedger l;
        l.start(address, 7, mark(7));
        static_cast<void>(read(l, 7));
        CHECK(unread(l.replacing(address, 9, mark(9))) == 2, "boots 8 and 9 replaced unread");
        CHECK(nothing(read(l, 8)), "boot 8, late: settled already");
        CHECK(nothing(read(l, 9)), "boot 9, late: settled already");
        CHECK(nothing(read(l, 10)), "boot 10: read");
    }
    {   // a late boot whose session left no line (a probe failure dropped its bytes) is taken back: unread after all
        BootLedger l;
        l.start(address, 7, mark(7));
        static_cast<void>(read(l, 7));
        CHECK(nothing(read(l, 8)), "boot 8, late");
        l.notRead(8);
        CHECK(unread(read(l, 9)) == 1, "boot 8 not read after all: unread when boot 9 is read");
        BootLedger m;
        m.start(address, 7, mark(7));
        static_cast<void>(read(m, 7));
        static_cast<void>(read(m, 8));
        m.notRead(8);
        CHECK(nothing(read(m, 8)), "boot 8's bytes come again: read after all");
        CHECK(nothing(read(m, 9)), "and nothing unread behind it");
    }
    {   // where the own count is not known (the words at the session's start not read whole): the count read with the
        // bytes, a later boot's - the read boot taken as the next one after those settled
        BootLedger l;
        l.start(address, 7, mark(7));
        static_cast<void>(read(l, 7));
        CHECK(nothing(l.bytesRead(10, mark(10), mark(8))),
              "boot 8 late, own count unknown: nothing said");
        CHECK(nothing(l.bytesRead(10, mark(10), mark(8))), "the same boot again: nothing");
        CHECK(unread(read(l, 10)) == 1, "boot 9 never handed out: unread");
        l.notRead(10);
        CHECK(unread(read(l, 11)) == 1, "a boot read with its own count is taken back by it");
        // a later boot started the count again (it found the RAM lost): no boot settled for the late one
        BootLedger m;
        m.start(address, 7, mark(7));
        static_cast<void>(read(m, 7));
        CHECK(nothing(m.bytesRead(1, mark(9), mark(8))),
              "boot 8 late, the count restarted by boot 9: nothing");
        auto const  v = m.bytesRead(2, mark(10));
        auto const* u = std::get_if<BootLedger::Uncountable>(&v);
        CHECK(u != nullptr && u->from == 7 && u->to == 1,
              "boot 10 read: uncountable from where it stood, 7");
    }
}

// The image's side (detail/RttEpoch.hpp) on the host: its two words, a boot (the epoch bump, .bss zeroed), a record.
namespace image {
    namespace d = uc_log::Detail;

    void boot() {
        d::epochBlockStale();
        d::epochBlockReady();
        d::bootLogged = false;
    }

    BootLedger::Count logged() {
        return static_cast<BootLedger::Count>(uc_log_boot_words[1] >> 16U);
    }
}   // namespace image

void imageSide() {
    namespace d          = uc_log::Detail;
    uc_log_boot_words[0] = 0x1234'5678U;   // what a power-on left
    uc_log_boot_words[1] = 0x9abc'def0U;
    {   // an image whose main never calls logBoot: its first record counts the boot, one lost boot is 1
        BootLedger l;
        image::boot();
        d::noteRecord();
        l.start(address, image::logged(), mark(image::logged()));
        CHECK(nothing(l.bytesRead(image::logged(), mark(image::logged()), mark(image::logged()))),
              "the boot read");
        image::boot();   // logs, nobody reads it
        d::noteRecord();
        d::noteRecord();
        image::boot();   // parked before main: never logs
        image::boot();   // read
        d::noteRecord();
        CHECK(unread(l.bytesRead(image::logged(), mark(image::logged()), mark(image::logged())))
                == 1,
              "one boot that logged lost: 1, the one that never logged: 0");
    }
    {   // a boot counts once, however many records
        image::boot();
        auto const before = image::logged();
        d::noteRecord();
        d::noteRecord();
        d::countLoggedBoot();   // the other core's first record of the same boot
        CHECK(image::logged() == static_cast<BootLedger::Count>(before + 1U),
              "one boot, one count");
        CHECK(d::loggedBootCount() == image::logged(),
              "uc_log::bootsThatLogged()'s word: the count the printer reads");
    }
    {   // a count whose complement does not match (the RAM was not kept): it starts again, never counted on
        uc_log_boot_words[0] = 0x30;
        uc_log_boot_words[1] = 0xcae2'1bc8U;   // junk
        uc_log_boot_words[2] = 0x1234'5678U;
        d::bootLogged        = false;
        d::noteRecord();
        CHECK(image::logged() == 1
                && uc_log_boot_words[2] == (~uc_log_boot_words[1] ^ d::restartMark),
              "junk: the count starts at 1, marked as restarted");
        image::boot();
        d::noteRecord();
        CHECK(image::logged() == 2 && uc_log_boot_words[2] == ~uc_log_boot_words[1],
              "the next boot counts on, unmarked");
        CHECK(d::keptLogged(0x0007'0003U, ~0x0007'0003U) == 0x0007'0003U
                && d::keptLogged(0x0007'0003U, ~0x0007'0003U ^ d::restartMark) == 0x0007'0003U
                && !d::keptLogged(0x0007'0003U, 0),
              "keptLogged: the word with its complement, plain or marked, nothing else");
    }
    {   // two cores both see the boot uncounted and both write: the same value
        std::uint32_t const word  = 0x0007'0003U;
        auto const          first = d::countedBoot(word, 4U);
        CHECK(first == 0x0008'0004U, "counted: count+1, the epoch's low half as mark");
        CHECK(d::countedBoot(first, 4U) == first, "the other core, after: no second count");
        CHECK(d::countedBoot(word, 0x1'0004U) == first, "only the epoch's low half marks the boot");
        CHECK(d::countedBoot(0x0007'0004U, 0x0104U) == 0x0008'0104U,
              "the whole low half: epoch 0x104 is not epoch 4");
        CHECK(d::countedBoot(0xFFFF'0003U, 4U) == 0x0000'0004U, "the count wraps modulo 2^16");
    }
}

// The boot a printer before read last, and one read behind it (BootLedger::ReadBoot): how many logged in between, or that
// the count did not go on from there.
void acrossPrinters() {
    using ReadBoot = BootLedger::ReadBoot;
    auto const of  = [](std::uint32_t count, std::uint32_t epoch) {
        return ReadBoot{.epoch = epoch, .logged = (count << 16U) | (epoch & 0xFFFFU)};
    };
    auto const before = of(8, 0x1'0004);
    auto const lost   = [](BootLedger::Verdict const& v) {
        return std::holds_alternative<BootLedger::Uncountable>(v);
    };
    CHECK(nothing(of(8, 0x1'0004).unreadSince(before)), "the same boot");
    CHECK(nothing(of(9, 0x1'0006).unreadSince(before)), "the one behind it");
    CHECK(nothing(of(9, 0x1'0020).unreadSince(before)), "behind starts that never logged");
    {
        auto const  v = of(11, 0x1'000A).unreadSince(before);
        auto const* u = std::get_if<BootLedger::Unread>(&v);
        CHECK(u != nullptr && u->boots == 2 && u->from == 8 && u->to == 10 && !u->replacing,
              "two between, 8 -> 10");
    }
    CHECK(unread(of(1, 0x1'0008).unreadSince(of(0xFFFEU, 0x1'0000))) == 2, "across the wrap");
    {   // the log began in a boot that had not logged yet: the count's word is an earlier boot's
        ReadBoot const none{.epoch = 0x1'0004, .logged = 0x0007'0002};
        CHECK(nothing(of(8, 0x1'0004).unreadSince(none)), "its own first record");
        CHECK(nothing(of(8, 0x1'0006).unreadSince(none)), "it never logged");
        CHECK(unread(of(9, 0x1'0006).unreadSince(none)) == 1, "it logged, nobody read it");
    }
    CHECK(lost(of(8, 0x1'0006).unreadSince(before)), "another boot with the same count");
    CHECK(lost(of(7, 0x1'0006).unreadSince(before)), "the count went back");
    CHECK(lost(of(10, 0x1'0004).unreadSince(before)), "two further in the same boot");
    CHECK(lost(of(11, 0x1'0006).unreadSince(before)), "more boots than starts");
    CHECK(lost(of(9, 0x1'0002).unreadSince(before)), "an epoch that went back");
    CHECK(lost(of(9, 0x5EAD'BEEE).unreadSince(before)), "another epoch: the RAM was not kept");
    CHECK(nothing(of(9, 0x1'0004 + 0x7FFE).unreadSince(before))
            && lost(of(9, 0x1'0004 + 0x8000).unreadSince(before)),
          "as many starts as the marks tell apart, no more");

    // from the count's words as a session began
    CHECK(ReadBoot::of(6, 0x0008'0004, ~0x0008'0004U) == of(9, 6), "not logged yet: one more");
    CHECK(ReadBoot::of(6, 0x0009'0006, ~0x0009'0006U) == of(9, 6), "logged");
    CHECK(ReadBoot::of(6, 0x1234'5678, 0x1111'1111) == of(1, 6), "words not kept: it starts again");

    auto const since = [&](std::uint32_t epoch, std::uint32_t logged, std::uint32_t check) {
        return ReadBoot::restartedSince(of(8, 4), epoch, logged, check);
    };
    constexpr auto mark1 = uc_log::Detail::restartMark;
    CHECK(!since(6, 0x0009'0006, ~0x0009'0006U), "counted on");
    CHECK(since(6, 0x0001'0006, ~0x0001'0006U ^ mark1), "this boot started it again");
    CHECK(since(8, 0x0001'0006, ~0x0001'0006U ^ mark1), "the one before it did");
    CHECK(since(6, 0x1234'5678, 0x1111'1111), "words not kept");
    CHECK(!since(6, 0x0008'0004, ~0x0008'0004U ^ mark1), "the boot read last did: known");
    CHECK(!since(4, 0x0001'0004, ~0x0001'0004U ^ mark1), "still the boot read last");
}
}   // namespace

int main(int    argc,
         char** argv) {
    return uc_log::test::run(argc,
                             argv,
                             {
                               {         "cases",          cases},
                               {     "lateBoots",      lateBoots},
                               {"acrossPrinters", acrossPrinters},
                               {     "imageSide",      imageSide},
    });
}
