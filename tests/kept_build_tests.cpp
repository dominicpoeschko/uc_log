// printer/KeptBuild.hpp on the virtual clock: a tree of files that is built anew under a printer, and a target that
// runs what somebody flashed. Which build's files a session begins with - by the build ids in RAM, by the note in the
// flash, without either -, what is said of it, and what the map's facts, the strings and the loss ledger's watch are
// meanwhile. All of it is asked as the reader asks it: through the ImageSource jlinkPrinter.cpp gives it.
#include "support/Check.hpp"
#include "support/FakeTargetPort.hpp"
#include "support/HexFile.hpp"
#include "uc_log/detail/BuildId.hpp"
#include "uc_log/detail/Lifetimebound.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/CortexM.hpp"
#include "uc_log/printer/FirmwareCheck.hpp"
#include "uc_log/printer/KeptBuild.hpp"
#include "uc_log/printer/LossLedgerWatch.hpp"
#include "uc_log/printer/MapFacts.hpp"
#include "uc_log/printer/MapImage.hpp"
#include "uc_log/printer/MessageLog.hpp"
#include "uc_log/printer/RttReader.hpp"
#include "uc_log/printer/RunningImage.hpp"
#include "uc_log/printer/TargetLoss.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <variant>
#include <vector>

namespace {
using State = uc_log::printer::control::FirmwareState;
using std::chrono_literals::operator""ms;
using std::chrono_literals::operator""s;
using Clock = uc_log::printer::Clock;

/// A build of the firmware: what its files say, and what the target holds once it is flashed.
struct Image {
    std::uint8_t  number;   // its build id counts on from it: number, number + 1, ...
    std::uint32_t block{0x2000'0100U};
    std::uint32_t words{0x2000'0000U};   // its boot words
    std::uint32_t ledger{0};             // 0: none
    std::uint32_t table{0x1000'0000U};
    bool          hasNote{true};

    [[nodiscard]] std::uint32_t note() const { return table + 8; }

    /// The vector table's first two words, the build-id note, a byte of code.
    [[nodiscard]] std::vector<std::byte> bytes() const {
        std::vector<std::byte> out;
        for(std::uint32_t const word :
            {0x2000'8000U, table + 0x101U, 4U, 20U, hasNote ? 3U : 1U, 0x0055'4E47U})
        {
            for(unsigned i = 0; i != 4; ++i) {
                out.push_back(static_cast<std::byte>((word >> (8U * i)) & 0xFFU));
            }
        }
        out.append_range(uc_log::test::countingBytes(20, number));
        out.push_back(std::byte{number});
        return out;
    }

    /// The text of its one string, which names it.
    [[nodiscard]] std::string text() const { return fmt::format("a line of build {}", number); }
};

/// The tree the printer reads, the target, and what the reader asks between them.
struct Bench {
    std::filesystem::path dir
      = std::filesystem::temp_directory_path() / fmt::format("uc_log_kept_build_{}", ::getpid());
    std::filesystem::path                          mapFile     = dir / "fw.map";
    std::filesystem::path                          hexFile     = dir / "fw_flash.hex";
    std::filesystem::path                          catalogFile = dir / "fw_strings.json";
    std::optional<std::filesystem::file_time_type> firstFile{};
    int                                            written{0};   // files since then, one a second

    std::map<std::uint32_t, std::byte> memory{};
    std::uint32_t                      vtor{0};
    std::optional<Image>               flashed{};
    bool                               unreadable{false};   // every read fails
    bool                               flashUnreadable{false};
    int                                flashReads{0};
    std::function<void()>              beforeRead{};

    struct Said {
        State       state;
        std::string text;
        bool        isError;
    };

    std::vector<Said>              said{};
    uc_log::printer::MapFacts      facts{mapFile};
    uc_log::printer::FirmwareCheck check{};
    uc_log::printer::KeptBuild     kept;
    uc_log::printer::ImageSource   image{.block = {}, .hexFile = {}, .catalog = {}};

    explicit Bench(Image const& first,
                   bool         ramImage = false)
      : kept{
          {.hex      = hexFile.string(),
           .catalog  = catalogFile,
           .ramImage = ramImage},
          facts,
          check,
          [this](State              state,
                 std::string const& text,
                 bool               isError) { said.push_back({state, text, isError}); }
    } {
        uc_log::printer::answerFromMap(image, facts);
        uc_log::printer::answerFromKept(image, kept);
        std::filesystem::create_directories(dir);
        build(first);
    }

    ~Bench() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    Bench(Bench const&)            = delete;
    Bench& operator=(Bench const&) = delete;

    // ---- the tree, in the order a build writes it

    void writeMap(Image const& of) {
        std::string text = fmt::format(
          "{0:08x} {0:08x}       30     1                 uc_log::Detail::rttControlBlock\n"
          "{1:08x} {1:08x}       14     4                 uc_log_boot_words\n"
          "{2:08x} {2:08x}        0     1         _LINKER_build_id_ = .\n"
          "{3:08x} {3:08x}        0     1         _LINKER_vectors_start_ = .\n",
          of.block,
          of.words,
          of.note(),
          of.table);
        if(of.ledger != 0) {
            text += fmt::format(
              "{0:08x} {0:08x}       20     1                 uc_log::Detail::LossMembers<B, L, "
              "2u>::lossLedger\n",
              of.ledger);
        }
        write(mapFile, text);
    }

    void writeHex(Image const& of) {
        write(hexFile,
              uc_log::test::hexText({
                {of.table, of.bytes()}
        }));
    }

    void writeCatalog(Image const& of) {
        write(catalogFile,
              fmt::format(R"j({{"StringConstants": [{{"id": 5, "fmt": "{}", "args": []}}], )j"
                          R"j("Sites": {{}}, "FrameCheck": true, "Types": {{}}}})j",
                          of.text()));
    }

    void writeCatalogText(std::string_view text) { write(catalogFile, text); }

    [[nodiscard]] std::filesystem::file_time_type catalogTime() const {
        return std::filesystem::last_write_time(catalogFile);
    }

    void catalogTime(std::filesystem::file_time_type time) const {
        std::filesystem::last_write_time(catalogFile, time);
    }

    void build(Image const& next) {
        writeMap(next);
        writeHex(next);
        writeCatalog(next);
    }

    // ---- the target

    /// Another tool's flashing: the RAM stays as it is until the image boots.
    void flash(Image const& next) {
        flashed = next;
        auto at = next.table;
        for(auto const b : next.bytes()) { memory[at++] = b; }
    }

    /// The core out of a reset, the image's start-up through: the epoch moved, its id written for it.
    void boot() {
        auto const& runs = uc_log::test::need(flashed, "an image that was flashed");
        vtor             = runs.table;
        std::uint32_t epoch{};
        for(unsigned i = 0; i != 4; ++i) {
            epoch |= std::to_integer<std::uint32_t>(memory[runs.words + i]) << (8U * i);
        }
        epoch = ((epoch + 1U) | 1U) + 1U;
        for(unsigned i = 0; i != 4; ++i) {
            memory[runs.words + i] = static_cast<std::byte>((epoch >> (8U * i)) & 0xFFU);
        }
        for(unsigned i = 0; i != 8; ++i) {
            memory[runs.words + 12 + i]
              = static_cast<std::byte>((runs.number + i) ^ (epoch >> (8U * (i % 4U))));
        }
    }

    uc_log::printer::DirectMemoryRead reader() UC_LOG_LIFETIMEBOUND {
        return [this](std::uint32_t address, std::span<std::byte> out) {
            Clock::sleep_for(1ms);   // a round trip
            if(beforeRead) { beforeRead(); }
            bool const inFlash = address >= 0x1000'0000U && address < 0x2000'0000U;
            if(unreadable || (inFlash && flashUnreadable)) { return false; }
            if(inFlash) { ++flashReads; }
            for(std::size_t i = 0; i != out.size(); ++i) {
                out[i] = address == uc_log::printer::cortex_m::vtor
                         ? static_cast<std::byte>((vtor >> (8U * i)) & 0xFFU)
                         : at(address + static_cast<std::uint32_t>(i));
            }
            return true;
        };
    }

    [[nodiscard]] std::byte at(std::uint32_t address) const {
        auto const it = memory.find(address);
        return it != memory.end() ? it->second : std::byte{0};
    }

    // ---- the printer

    /// A session start as the reader makes it; what the check said of it (none: nothing) and whether the log is
    /// decoded.
    std::optional<State> session() {
        auto const before = said.size();
        image.onSessionStart(reader(), {});
        open = gate();
        return said.size() == before ? std::nullopt : std::optional{said.back().state};
    }

    /// Whether the log may be decoded, asked again (a session that is held).
    bool gate() { return image.decodeGate(reader(), {}); }

    /// Whether it may within a while, asked every now and then as the reader does in a hold.
    bool gateOpens() {
        for(unsigned looks = 0; looks != 20; ++looks) {
            if(gate()) { return true; }
            Clock::sleep_for(500ms);
        }
        return false;
    }

    /// A look for a boot's block in the wait for it: whether the files changed.
    bool stillWaiting() { return image.stillWaiting(reader()); }

    /// Whether the files in use are the image's: the map's facts and the strings.
    [[nodiscard]] bool uses(Image const& of) {
        auto const strings = kept.catalog();
        auto const map     = facts.get();
        return strings && (*strings)->strings.at(5).starts_with(of.text()) && map->block
            && map->block->address == of.block;
    }

    bool open{false};

private:
    void write(std::filesystem::path const& file,
               std::string_view             text) {
        std::ofstream{file} << text;
        if(!firstFile) { firstFile = std::filesystem::last_write_time(file); }
        std::filesystem::last_write_time(file, *firstFile + std::chrono::seconds{written++});
    }
};

constexpr Image a{.number = 10};
constexpr Image b{.number = 50, .block = 0x2000'0400U};
constexpr Image c{.number = 90, .block = 0x2000'0800U};

// The files change in the middle of a session and nobody flashes: this session and those of the boots behind it go on
// with the files of the build that runs; once the new one is flashed, with its.
void rebuiltUnderTheLog() {
    Bench bench{a};
    bench.flash(a);
    bench.boot();
    CHECK(bench.session() == State::match && bench.open && bench.uses(a), "the build runs");
    auto const match = bench.check.get().build;
    bench.build(b);
    CHECK(bench.uses(a), "built anew within the session: its files stay in use");
    bench.boot();
    auto const start = Clock::now();
    CHECK(bench.session() == State::earlier && bench.open && bench.uses(a),
          "the build before boots again: decoded with its own files");
    CHECK(bench.flashReads == 0 && Clock::now() - start < 100ms,
          "known by its id in RAM: no wait, no read of the flash");
    CHECK(bench.check.get().build == match, "the status has the build that runs");
    CHECK(bench.said.back().isError && bench.said.back().text.contains("does NOT run")
            && bench.said.back().text.contains("built anew") == false,
          "said as an error: the target does not run the files of the tree");
    bench.boot();
    CHECK(bench.session() == State::earlier && !bench.said.back().isError && bench.uses(a),
          "and at the next boot as a status line");
    bench.build(c);
    bench.boot();
    CHECK(bench.session() == State::earlier && bench.said.back().isError && bench.uses(a),
          "built anew once more: an error again, the same files");
    bench.flash(c);
    bench.boot();
    CHECK(bench.session() == State::match && bench.open && bench.uses(c), "the new build flashed");
    bench.build(a);
    bench.boot();
    CHECK(bench.session() == State::earlier && bench.uses(c), "it is the one kept from then on");
}

// A boot between two files of a build: what is there of the new one is not used, nor taken for a build.
void rebuildUnderWay() {
    Bench bench{a};
    bench.flash(a);
    bench.boot();
    CHECK(bench.session() == State::match, "the build runs");
    bench.writeMap(b);
    bench.boot();
    CHECK(bench.session() == State::match && bench.open && bench.uses(a),
          "the new map with the old hex file: the hex file is what the target runs");
    CHECK(!bench.said.back().isError && bench.said.back().text.contains("a link that failed"),
          "said as that");
    bench.unreadable = true;
    CHECK(bench.session() == State::unchecked && bench.open && bench.uses(a)
            && !bench.said.back().text.contains("built anew"),
          "nor is it said to be built anew where the target cannot be read");
    bench.unreadable = false;
    bench.writeHex(b);
    bench.boot();
    CHECK(bench.session() == State::earlier && bench.uses(a), "and with the replaced catalog");
    std::filesystem::remove(bench.catalogFile);
    bench.boot();
    CHECK(bench.session() == State::earlier && bench.uses(a), "a catalog that is gone");
    bench.writeCatalog(b);
    bench.boot();
    CHECK(bench.session() == State::earlier && bench.uses(a), "the whole new build");
    bench.build(a);
    bench.boot();
    CHECK(bench.session() == State::match && bench.uses(a), "the build that runs, built again");
}

// A session of the boot the last one was in (the probe's connection was lost): the id in RAM is the one seen before,
// and stays there under an image flashed since - the note in the flash says it, once a boot had its time.
void sameBoot() {
    Bench bench{a};
    bench.flash(a);
    bench.boot();
    CHECK(bench.session() == State::match, "the build runs");
    bench.build(b);
    CHECK(bench.session() == State::earlier && bench.uses(a) && bench.flashReads == 1,
          "the same boot: known by its note, one read");
    bench.flashUnreadable = true;
    CHECK(bench.session() == State::earlier && bench.uses(a),
          "a flash that cannot be read: by the id in RAM");
    bench.flashUnreadable = false;
    bench.flash(b);
    CHECK(bench.session() == State::match && bench.uses(b),
          "the new build flashed and not booted yet: the old id in RAM is not taken for it");
}

// Another tool flashes the new build. The RAM holds the old one's words until the new one is through its start-up - and
// behind it, where the new one has its words elsewhere.
void flashedByAnotherTool() {
    for(auto const words : {a.words, 0x2000'0040U}) {
        Image fresh = b;
        fresh.words = words;
        Bench bench{a};
        bench.flash(a);
        bench.boot();
        CHECK(bench.session() == State::match, "the build runs");
        bench.build(fresh);
        bench.boot();   // a boot nobody saw: its epoch is not the one of the last session
        bench.flash(fresh);
        bench.vtor       = 0;
        int reads        = 0;
        bench.beforeRead = [&] {
            if(++reads == 20) { bench.boot(); }
        };
        if(words != a.words) {
            CHECK(bench.session() == State::match && bench.open && bench.uses(fresh),
                  "words elsewhere: the old id is no sign, the new one is waited for");
        } else {
            bench.boot();
            CHECK(bench.session() == State::match && bench.open && bench.uses(fresh),
                  "the new build's id over the old one's");
        }
        CHECK(std::ranges::none_of(bench.said, [](auto const& s) { return s.isError; }),
              "nothing said against it");
    }
}

// A third image: neither the tree's nor the kept one's strings are its. The kept build is known again when it is back.
void aThirdImage() {
    Bench bench{a};
    bench.flash(a);
    bench.boot();
    CHECK(bench.session() == State::match, "the build runs");
    bench.build(b);
    bench.flash(c);
    bench.boot();
    CHECK(bench.session() == State::different && !bench.open, "another image: not decoded");
    CHECK(!bench.gate(), "nor later");
    bench.flash(a);
    bench.boot();
    CHECK(bench.gate(), "the kept build is back: the gate opens");
    CHECK(bench.session() == State::earlier && bench.open && bench.uses(a), "with its files");
    // a loader in front of it that takes its time: its own table, the kept build's words from the boot before
    bench.boot();   // a boot nobody saw
    bench.vtor = 0x1010'0000U;
    CHECK(bench.session() == State::different && !bench.open, "a loader runs");
    bench.boot();
    CHECK(bench.gate() && bench.session() == State::earlier, "it hands over: decoded");
    // the same behind a power-up: RAM that comes up as it did before gives the boot the epoch of the one seen last, and
    // the note says it
    bench.memory.clear();
    bench.flash(a);
    bench.boot();
    CHECK(bench.session() == State::earlier, "a cold boot");
    bench.vtor = 0x1010'0000U;
    CHECK(bench.session() == State::different && !bench.open, "a cold boot into the loader");
    bench.memory.clear();
    bench.flash(a);
    bench.boot();
    bench.flashReads = 0;
    CHECK(!bench.gate() && bench.flashReads == 0,
          "it hands over: the note is not read at every look");
    Clock::sleep_for(uc_log::printer::KeptBuild::noteRecheck);
    CHECK(bench.gate(), "but now and then: decoded");
}

// A loader in front of the kept build that hands over at any moment of the printer's look. Where the gate finds the
// kept build running, what the check found is over: the session begins right behind it, with that build's files.
void aLoaderHandsOver() {
    for(auto const after : {500ms, 1500ms, 1900ms, 3000ms}) {
        Bench bench{a};
        bench.flash(a);
        bench.boot();
        CHECK(bench.session() == State::match, "the build runs");
        auto const match = bench.check.get().build;
        bench.build(b);
        bench.vtor           = 0x1010'0000U;   // a reset: the loader runs
        auto const reset     = Clock::now();
        bool       handsOver = true;
        bench.beforeRead     = [&] {
            if(handsOver && Clock::now() - reset >= after) {
                handsOver = false;
                bench.boot();
            }
        };
        auto const found = [&] {
            return bench.uses(a) && bench.check.get().state == State::earlier
                && bench.check.get().build == match && bench.said.back().state == State::earlier;
        };
        static_cast<void>(bench.session());
        if(!bench.open) {   // held, as the reader does it
            CHECK(after == 3000ms && bench.check.get().state == State::different,
                  "a loader that takes longer than the look: another image so far");
            CHECK(bench.gateOpens() && bench.check.get().state == State::earlier,
                  "the gate opens, for the build that runs");
            auto const start = Clock::now();
            CHECK(bench.session() == State::earlier && Clock::now() - start < 100ms,
                  "the session behind it begins at once: that boot was looked at");
        }
        CHECK(bench.open && found(), "decoded with the files of the build that runs, and said so");
        // that boot counts for the session that began with it alone
        bench.flash(b);
        CHECK(bench.session() != State::earlier && !bench.uses(a),
              "another image flashed, the ids in RAM as they were: looked at again");
    }
}

// The gate opens for the kept build, and the new one is flashed and boots before the session begins.
void flashedBehindTheGate() {
    Bench bench{a};
    bench.flash(a);
    bench.boot();
    CHECK(bench.session() == State::match, "the build runs");
    bench.build(b);
    bench.vtor = 0x1010'0000U;   // a reset: a loader that stays
    CHECK(bench.session() == State::different && !bench.open, "held");
    bench.boot();
    CHECK(bench.gateOpens() && bench.check.get().state == State::earlier, "the build before runs");
    bench.flash(b);
    bench.boot();
    CHECK(bench.session() == State::match && bench.open && bench.uses(b),
          "the session is the new one's");
}

// Nothing of the target can be read at the session start (a reset in the middle of it): the build that was seen to
// run is likelier than one nobody saw.
void nothingRead() {
    Bench bench{a};
    bench.flash(a);
    bench.boot();
    CHECK(bench.session() == State::match, "the build runs");
    auto const match = bench.check.get().build;
    bench.build(b);
    bench.unreadable = true;
    CHECK(bench.session() == State::unchecked && bench.open && bench.uses(a)
            && bench.check.get().build == match,
          "unreadable: unchecked, with the kept files");
    CHECK(bench.said.back().isError && bench.said.back().text.starts_with("firmware not checked"),
          "and said so");
    // something waits for the reader: nothing is concluded
    auto const before = bench.said.size();
    bench.image.onSessionStart(bench.reader(), [] { return true; });
    CHECK(bench.said.size() == before && bench.uses(a), "left: nothing said, the files stay");
}

// The wait behind a reset looks for the control block of the files in use: they follow what is on the target.
void theWaitForABlock() {
    Bench bench{a};
    CHECK(!bench.stillWaiting() && bench.uses(a), "nothing seen to run yet: the tree's");
    bench.flash(a);
    bench.boot();
    CHECK(bench.session() == State::match, "the build runs");
    CHECK(!bench.stillWaiting() && bench.uses(a), "nothing changed");
    bench.build(b);
    CHECK(!bench.stillWaiting() && bench.uses(a),
          "built anew, not flashed: the old block is waited for");
    bench.flash(b);
    bench.vtor = 0;
    CHECK(!bench.stillWaiting() && bench.uses(a), "flashed and not booted yet: as before");
    bench.boot();
    CHECK(bench.stillWaiting() && bench.uses(b), "the new build booted: its block");
    CHECK(!bench.stillWaiting() && bench.uses(b), "told once");
    bench.flash(a);
    bench.boot();
    CHECK(bench.stillWaiting() && bench.uses(a), "and back");
    bench.unreadable = true;
    CHECK(!bench.stillWaiting() && bench.uses(a), "nothing read: as before");
    CHECK(bench.flashReads == 0, "the flash is left alone: a boot ROM may drive it");
}

// The wait asks at every look. Files that are no build are not read at each one, and are read again once a moment.
void aTreeThatIsNoBuild() {
    Bench bench{a};
    bench.flash(a);
    bench.boot();
    CHECK(bench.session() == State::match, "the build runs");
    bench.build(b);
    bench.writeCatalogText("{");   // cut short, as a full disk leaves it
    auto const time = bench.catalogTime();
    bench.flash(b);
    bench.boot();
    CHECK(!bench.stillWaiting() && bench.uses(a), "no strings: nothing to change to");
    // whole by now, and with the time it had: only another read tells
    bench.writeCatalog(b);
    bench.catalogTime(time);
    CHECK(!bench.stillWaiting(), "the same files as a moment ago: not read again");
    Clock::sleep_for(uc_log::printer::KeptBuild::treeRecheck);
    CHECK(bench.stillWaiting() && bench.uses(b), "a while later: the new build, whole");
}

// The printer's own flashing: its image is kept from then on, whatever the tree becomes before it is seen to run. One
// that failed leaves nothing to believe in.
void thePrintersFlashing() {
    Bench bench{a};
    bench.flash(a);
    bench.boot();
    CHECK(bench.session() == State::match, "the build runs");
    bench.build(b);
    CHECK(bench.image.hexFile() == bench.hexFile.string(), "the tree's hex file is flashed");
    bench.flash(b);
    bench.build(c);   // while it is flashed
    bench.image.downloaded();
    CHECK(bench.uses(b), "flashed: that build's files");
    bench.boot();
    CHECK(bench.session() == State::earlier && bench.open && bench.uses(b),
          "built anew meanwhile: the flashed build's files, not the tree's");
    static_cast<void>(bench.image.hexFile());   // and fails
    CHECK(bench.session() == State::different && !bench.open,
          "a flashing that failed: the tree's files are what counts");
}

// An image without a build id says nothing of itself in RAM: it is compared with the files of the tree alone.
void withoutABuildId() {
    Image plain   = a;
    plain.hasNote = false;
    Bench bench{plain};
    bench.flash(plain);
    bench.boot();
    CHECK(bench.session() == State::match && bench.open && bench.uses(plain),
          "compared with the flash: a match");
    bench.build(b);
    bench.boot();
    CHECK(bench.session() == State::different && !bench.open, "built anew: not decoded");
}

// A session's constants come from the files it works with - the kept build's, whatever the tree holds by then - and
// with no read of the flash; none where nobody knows which build runs.
void theImagesConstants() {
    Bench bench{a};
    CHECK(!bench.image.constants(a.table, 4), "no session yet: not known");
    bench.flash(a);
    bench.boot();
    CHECK(bench.session() == State::match, "the build runs");
    auto const bytes      = a.bytes();
    auto const end        = a.table + static_cast<std::uint32_t>(bytes.size());
    int const  flashReads = bench.flashReads;
    CHECK(bench.image.constants(a.table, bytes.size()) == bytes, "all of it");
    CHECK(bench.image.constants(end - 1, 32) == std::vector{bytes.back()}, "up to its end");
    CHECK(!bench.image.constants(end, 1) && !bench.image.constants(a.table - 1, 4)
            && !bench.image.constants(0x2000'0000U, 4),
          "nothing beside it");
    bench.build(b);
    CHECK(bench.image.constants(end - 1, 1) == std::vector{bytes.back()},
          "built anew: the running build's");
    CHECK(bench.flashReads == flashReads, "the flash is not read for any of it");
    bench.flash(c);
    bench.boot();
    CHECK(bench.session() == State::different && !bench.image.constants(a.table, 4),
          "another image runs: not known");
}

// An image that lives in RAM: its note is in RAM too. A reset ends it.
void aRamImage() {
    Image first  = a;
    Image second = b;
    first.table = second.table = 0x2001'0000U;
    Bench bench{first, true};
    bench.flash(first);
    bench.boot();
    CHECK(bench.session() == State::match && bench.uses(first), "the RAM image runs");
    bench.build(second);
    CHECK(bench.session() == State::earlier && bench.open && bench.uses(first),
          "built anew: it runs on, with its files");
    bench.vtor = 0;
    CHECK(bench.session() == State::unchecked && bench.said.back().text.contains("no image runs"),
          "reset: nothing runs, its bytes in RAM are no sign");
}

// A load of an image that lives in RAM takes the tree's hex file, whatever is in use: it starts at that one's table.
void aRamImageBuiltAnew() {
    Image first  = a;
    Image second = b;
    first.table  = 0x2001'0000U;
    second.table = 0x2001'0200U;
    Bench bench{first, true};
    bench.flash(first);
    bench.boot();
    CHECK(bench.session() == State::match, "the RAM image runs");
    bench.build(second);
    CHECK(bench.uses(first), "built anew: its files stay in use");
    auto const start = bench.image.ramImage();
    CHECK(start && start->vectorTable == second.table
            && start->resetVector == second.table + 0x101U,
          "the next load starts the new one");
    CHECK(bench.image.hexFile() == bench.hexFile.string(), "whose hex file it takes");
    bench.flash(second);
    bench.image.downloaded();
    bench.boot();
    CHECK(bench.session() == State::match && bench.uses(second), "loaded: its files");
    Bench const inFlash{a};
    CHECK(!inFlash.image.ramImage, "an image in flash is not loaded at a reset");
}

// The loss ledger of the build that runs is read on after a rebuild, and only it: a record lost behind the rebuild was
// never told, and the new map's address holds the running image's other data.
void theLedgerOfTheRunningBuild() {
    static constexpr std::uint32_t ledgerAt = 0x2007'9780U;
    static constexpr std::uint32_t movedTo  = 0x2007'9790U;
    Image                          first    = a;
    Image                          second   = b;
    first.ledger                            = ledgerAt;
    second.ledger                           = movedTo;
    Bench bench{first};
    bench.flash(first);
    bench.boot();
    CHECK(bench.session() == State::match, "the build runs");
    auto const lost = [&](std::uint32_t ledger, std::uint8_t count) {
        bench.memory[ledger + 16] = std::byte{count};   // the no-ring slot
    };
    std::mutex                   memoryMutex;
    uc_log::test::FakeTargetPort port{
      [&](std::span<uc_log::printer::TargetOp const> ops) -> uc_log::printer::TargetPort::Result {
          std::vector<std::vector<std::byte>> out;
          for(auto const& op : ops) {
              auto const&                        r = std::get<uc_log::printer::target_op::Read>(op);
              std::vector<std::byte>             raw(r.size);
              std::scoped_lock<std::mutex> const lock{memoryMutex};
              static_cast<void>(bench.reader()(r.address, raw));
              out.push_back(std::move(raw));
          }
          return out;
      }};
    uc_log::printer::MessageLog messages;
    uc_log::printer::TargetLoss loss;
    std::mutex                  lossMutex;
    uc_log::printer::HexBuildId hex{bench.hexFile};
    auto const                  change = [&](std::function<void()> const& what) {
        std::scoped_lock<std::mutex> const lock{memoryMutex};
        what();
    };
    {
        uc_log::printer::LossLedgerWatch const watch{bench.facts,
                                                     port,
                                                     loss,
                                                     lossMutex,
                                                     messages,
                                                     [](bool) {},
                                                     hex,
                                                     [] { return false; }};
        Clock::sleep_for(5s);
        CHECK(messages.newest(10).empty(), "nothing lost");
        change([&] {
            bench.build(second);
            lost(movedTo, 77);
            lost(ledgerAt, 5);
        });
        Clock::sleep_for(15s);
    }
    auto const said = messages.newest(10);
    CHECK(said.size() == 1 && said[0].text.starts_with("5 log records from an interrupt level"),
          "built anew: the running build's loss is told, nothing of the new map's address");
}
}   // namespace

int main(int    argc,
         char** argv) {
    uc_log::printer::VirtualTime const virtualTime;
    return uc_log::test::run(argc,
                             argv,
                             {
                               {        "rebuiltUnderTheLog",         rebuiltUnderTheLog},
                               {           "rebuildUnderWay",            rebuildUnderWay},
                               {                  "sameBoot",                   sameBoot},
                               {      "flashedByAnotherTool",       flashedByAnotherTool},
                               {               "aThirdImage",                aThirdImage},
                               {          "aLoaderHandsOver",           aLoaderHandsOver},
                               {      "flashedBehindTheGate",       flashedBehindTheGate},
                               {               "nothingRead",                nothingRead},
                               {          "theWaitForABlock",           theWaitForABlock},
                               {        "aTreeThatIsNoBuild",         aTreeThatIsNoBuild},
                               {       "thePrintersFlashing",        thePrintersFlashing},
                               {           "withoutABuildId",            withoutABuildId},
                               {        "theImagesConstants",         theImagesConstants},
                               {                 "aRamImage",                  aRamImage},
                               {        "aRamImageBuiltAnew",         aRamImageBuiltAnew},
                               {"theLedgerOfTheRunningBuild", theLedgerOfTheRunningBuild},
    });
}
