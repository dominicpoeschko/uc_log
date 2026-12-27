// printer/FirmwareCheck.hpp on the virtual clock: a check at the session start says match / different / RAM image,
// the decode gate primes on its first call, re-checks a changed hex file and re-checks "different" every 2 s.
#include "support/Check.hpp"
#include "uc_log/detail/Lifetimebound.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/FirmwareCheck.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <string>
#include <unistd.h>
#include <vector>

namespace {
using State = uc_log::printer::control::FirmwareState;
using std::chrono_literals::operator""ms;
using std::chrono_literals::operator""s;

// 4 bytes 01 02 03 04 at 0x10000000, then a build-id note (detail/BuildId.hpp) with the hash A0 A1 ... B3
constexpr char const* hexWithNote
  = ":020000041000EA\n"
    ":1000000001020304040000001400000003000000CB\n"
    ":10001000474E5500A0A1A2A3A4A5A6A7A8A9AAAB34\n"
    ":08002000ACADAEAFB0B1B2B35C\n"
    ":00000001FF\n";
// the same with a note of another type (1, not NT_GNU_BUILD_ID 3): no build id
constexpr char const* hexWithOtherNote
  = ":020000041000EA\n"
    ":1000000001020304040000001400000001000000CD\n"
    ":10001000474E5500A0A1A2A3A4A5A6A7A8A9AAAB34\n"
    ":08002000ACADAEAFB0B1B2B35C\n"
    ":00000001FF\n";
constexpr std::uint32_t                ramBase = 0x2000'0000;
constexpr uc_log::printer::ImagePlaces place{
  .buildId = uc_log::printer::BuildIdPlace{.bootWords = ramBase, .note = 0x1000'0004}
};
// the same build with its vector table in the map: at the image's start, its first two words 04030201 and the note's 4
constexpr uc_log::printer::ImagePlaces placeWithTable{
  .buildId = place.buildId,
  .vectors = uc_log::printer::VectorTables{.boot = 0x1000'0000}};

// whose table the core uses, for an image that starts the second core on a table of its own
constexpr std::optional<uc_log::printer::VectorTables> bothCores{
  uc_log::printer::VectorTables{.boot       = 0x1000'0000,
                                .core1Begin = 0x1000'0128,
                                .core1End   = 0x1000'02D0}
};
using uc_log::printer::TableInUse;
static_assert(uc_log::printer::tableInUse(0x1000'0000U,
                                          bothCores)
              == TableInUse::ours);
static_assert(uc_log::printer::tableInUse(0x1000'0180U,
                                          bothCores)
              == TableInUse::ours);
static_assert(uc_log::printer::tableInUse(0x1000'02D0U,
                                          bothCores)
              == TableInUse::another);
static_assert(uc_log::printer::tableInUse(0U,
                                          bothCores)
              == TableInUse::none);
static_assert(uc_log::printer::tableInUse(ramBase,
                                          bothCores)
              == TableInUse::inRam);
static_assert(uc_log::printer::tableInUse(0x1000'0000U,
                                          std::nullopt)
              == TableInUse::unknown);
static_assert(uc_log::printer::tableInUse(std::nullopt,
                                          bothCores)
              == TableInUse::unknown);

// a vector table in RAM: the build's copy, or another image's
constexpr std::uint32_t ramTableAt = ramBase + 0x1000;

// 4 bytes 01 02 03 04 at 0x10000000
constexpr char const* hexImage
  = ":020000041000EA\n"
    ":0400000001020304F2\n"
    ":00000001FF\n";

struct Said {
    std::vector<State>       states;
    std::vector<std::string> texts;
    std::vector<bool>        errors;
};

struct Fixture {
    std::filesystem::path hex;
    // the target's flash from 0x10000000: the image's 4 bytes, then erased-looking zeros (a note-sized hex file reads
    // them in the flash compare)
    std::array<std::byte, 64> flash{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
    std::array<std::byte, 20>
                  ram{};     // uc_log's boot words at ramBase: [0] epoch, [3] [4] the id ^ epoch
    int           reads{};   // of the flash
    int           ramReads{};
    std::uint32_t vtor{};                               // the vector table the core uses
    std::array<std::byte, 8>              ramTable{};   // what stands at ramTableAt
    Said                                  said;
    uc_log::printer::FirmwareCheck        check;
    uc_log::printer::FirmwareCheck::EmitF emit = [this](State s, std::string const& t, bool e) {
        said.states.push_back(s);
        said.texts.push_back(t);
        said.errors.push_back(e);
    };

    explicit Fixture(char const* image = hexImage)
      : hex{std::filesystem::temp_directory_path()
            / ("uc_log_firmware_check_" + std::to_string(::getpid()) + ".hex")} {
        std::ofstream{hex} << image;
    }

    ~Fixture() { std::filesystem::remove(hex); }

    Fixture(Fixture const&)            = delete;
    Fixture& operator=(Fixture const&) = delete;

    // the boot words a boot of `epoch` leaves: the hash A0 A1 ... A7 (`last`: its last byte), each word XOR the epoch
    void bootWords(std::uint32_t epoch,
                   std::byte     last = std::byte{0xA7}) {
        std::array<std::byte, 8> id{};
        for(std::size_t i = 0; i != id.size(); ++i) { id[i] = static_cast<std::byte>(0xA0 + i); }
        id[7] = last;
        for(std::size_t i = 0; i != 4; ++i) {
            ram[i] = static_cast<std::byte>((epoch >> (8 * i)) & 0xFFU);
        }
        for(std::size_t i = 0; i != id.size(); ++i) { ram[12 + i] = id[i] ^ ram[i % 4]; }
    }

    // a probe round trip (a zero-time fake would hang a loop on the virtual clock)
    auto reader() UC_LOG_LIFETIMEBOUND {
        return [this](std::uint32_t address, std::span<std::byte> out) {
            uc_log::printer::Clock::sleep_for(1ms);
            if(address == uc_log::printer::cortex_m::vtor) {
                for(std::size_t i = 0; i != out.size(); ++i) {
                    out[i] = static_cast<std::byte>((vtor >> (8 * i)) & 0xFFU);
                }
                return true;
            }
            if(address == ramTableAt) {
                std::ranges::copy(std::span{ramTable}.first(out.size()), out.begin());
                return true;
            }
            if(address >= ramBase) {
                ++ramReads;
                for(std::size_t i = 0; i != out.size(); ++i) {
                    out[i] = ram[address - ramBase + i];
                }
                return true;
            }
            ++reads;
            for(std::size_t i = 0; i != out.size(); ++i) {
                out[i] = flash[address - 0x1000'0000U + i];
            }
            return true;
        };
    }
};

void matchAndDifferent() {
    Fixture f;
    f.check.check(f.hex.string(), false, f.reader(), f.emit);
    CHECK(f.said.states.size() == 1 && f.said.states[0] == State::match && !f.said.errors[0]
            && f.said.texts[0].starts_with("firmware matches "),
          "a match is a status line");
    CHECK(f.check.get().state == State::match, "and the summary says so");
    f.flash[2] = std::byte{9};
    f.check.check(f.hex.string(), false, f.reader(), f.emit);
    CHECK(f.said.states.size() == 2 && f.said.states[1] == State::different && f.said.errors[1]
            && f.said.texts[1].contains("does NOT run"),
          "a mismatch is an error");
}

void ramImage() {
    Fixture f;
    f.check.check(f.hex.string(), true, f.reader(), f.emit);
    CHECK(f.said.states.size() == 1 && f.said.states[0] == State::unchecked && !f.said.errors[0]
            && f.said.texts[0].contains("RAM image") && f.reads == 0,
          "a RAM image: unchecked, no error, nothing read");
}

void gate() {
    Fixture f;
    f.flash[0] = std::byte{7};
    f.check.check(f.hex.string(), false, f.reader(), f.emit);
    CHECK(!f.check.gate(f.hex.string(), false, f.reader(), f.emit) && f.said.states.size() == 1,
          "the first gate call primes: closed on the check, nothing read again");
    CHECK(!f.check.gate(f.hex.string(), false, f.reader(), f.emit) && f.said.states.size() == 1,
          "within 2 s: no new check");
    f.flash[0] = std::byte{1};
    uc_log::printer::Clock::sleep_for(2100ms);
    CHECK(f.check.gate(f.hex.string(), false, f.reader(), f.emit) && f.said.states.size() == 2
            && f.said.states[1] == State::match,
          "\"different\" re-checked after 2 s: a flash read that was wrong for a moment opens the "
          "gate");
    CHECK(f.check.gate(f.hex.string(), false, f.reader(), f.emit) && f.said.states.size() == 2,
          "a match is not re-checked");
    // a rebuilt hex that matches what runs
    f.flash[1] = std::byte{5};
    std::ofstream{f.hex} << ":020000041000EA\n:0400000001050304EF\n:00000001FF\n";
    std::filesystem::last_write_time(f.hex, std::filesystem::last_write_time(f.hex) + 1s);
    CHECK(f.check.gate(f.hex.string(), false, f.reader(), f.emit) && f.said.states.size() == 3
            && f.said.states[2] == State::match,
          "a changed hex file is checked again");
}

// The RAM copy of the build id, XOR the epoch it was written for, equal to the hex file's note: a match without a
// flash read. Another id, one an earlier boot left (written for another epoch: the stale RAM of another image), an odd
// epoch (a boot in its init), none (zeros), a hex file without a note or no place in the map: the flash is compared.
void buildId() {
    {
        Fixture f{hexWithNote};
        f.bootWords(0x1234'5678U);
        f.check.check(f.hex.string(), false, f.reader(), f.emit, place);
        CHECK(f.said.states.size() == 1 && f.said.states[0] == State::match && f.reads == 0
                && f.ramReads == 1
                && f.said.texts[0].contains("(build 9b6805e9, build id a0a1a2a3a4a5a6a7 in RAM"),
              "build id: the RAM copy matches - no flash read");
        f.bootWords(0x1234'5678U, std::byte{0});
        f.check.check(f.hex.string(), false, f.reader(), f.emit, place);
        CHECKF(f.said.states.size() == 2 && f.said.states[1] == State::different && f.reads != 0,
               "build id: another id in RAM - the flash is compared (%d reads)",
               f.reads);
    }
    {
        Fixture f{hexWithNote};
        f.bootWords(0x1234'5678U);
        f.ram[0] = std::byte{
          0x7a};   // a later boot moved the epoch on and wrote no id: the copy is an older boot's
        f.check.check(f.hex.string(), false, f.reader(), f.emit, place);
        CHECK(f.said.states.size() == 1 && f.said.states[0] == State::different && f.reads != 0,
              "build id: a copy written for another epoch (stale RAM) - the flash is compared");
    }
    {
        Fixture f{hexWithNote};
        f.bootWords(0x1234'5679U);   // odd: a boot in its init
        f.check.check(f.hex.string(), false, f.reader(), f.emit, place);
        CHECK(f.said.states.size() == 1 && f.reads != 0,
              "build id: an odd epoch - the flash is compared");
    }
    {
        Fixture f{hexWithNote};
        f.check.check(f.hex.string(), false, f.reader(), f.emit, place);
        CHECK(f.said.states.size() == 1 && f.reads != 0,
              "build id: none in RAM (zeros) - the flash is compared");
    }
    {
        Fixture f;   // no note at 0x10000004: the hex file ends there
        f.bootWords(0x1234'5678U);
        f.check.check(f.hex.string(), false, f.reader(), f.emit, place);
        CHECK(f.said.states.size() == 1 && f.said.states[0] == State::match && f.reads != 0
                && f.ramReads == 0,
              "build id: no note in the hex file - the flash is compared, RAM not read");
    }
    {
        Fixture f{hexWithOtherNote};
        f.bootWords(0x1234'5678U);
        f.check.check(f.hex.string(), false, f.reader(), f.emit, place);
        CHECK(f.reads != 0 && f.ramReads == 0,
              "build id: a note of another type - the flash is compared");
    }
    {
        Fixture f{hexWithNote};
        f.bootWords(0x1234'5678U);
        f.check.check(f.hex.string(), false, f.reader(), f.emit);
        CHECK(f.reads != 0 && f.ramReads == 0,
              "build id: no place in the map - the flash is compared");
    }
}

// The image's own word on what it is comes a moment behind a reset (its start-up copies the id before its
// constructors): the check waits for it, reading RAM only, up to buildIdWait - the flash window is not read while the
// boot may still set its flash interface up (an RP2350 image that switches its XIP read mode while the printer's read
// went through it locked up). Only the session start's check waits.
void buildIdLater() {
    {
        Fixture    f{hexWithNote};
        int        ramReadsUntilBoot = 5;   // the boot writes its words behind the fifth look
        auto const inner             = f.reader();
        auto const start             = uc_log::printer::Clock::now();
        f.check.check(
          f.hex.string(),
          false,
          [&](std::uint32_t address, std::span<std::byte> out) {
              if(address >= ramBase && --ramReadsUntilBoot == 0) { f.bootWords(0x1234'5678U); }
              return inner(address, out);
          },
          f.emit,
          place);
        CHECKF(f.said.states.size() == 1 && f.said.states[0] == State::match && f.reads == 0,
               "build id: written a moment behind the reset - waited for, the flash not read (%d "
               "flash reads)",
               f.reads);
        CHECK(uc_log::printer::Clock::now() - start < uc_log::printer::FirmwareCheck::buildIdWait,
              "build id: and not waited for longer than it took");
    }
    {
        Fixture    f{hexWithNote};
        auto const start = uc_log::printer::Clock::now();
        f.check.check(f.hex.string(), false, f.reader(), f.emit, place);
        CHECK(f.said.states.size() == 1 && f.reads != 0
                && uc_log::printer::Clock::now() - start
                     >= uc_log::printer::FirmwareCheck::buildIdWait,
              "build id: none comes - the flash compared once buildIdWait is over");
    }
    {
        Fixture    f{};   // an image without a build id note: nothing to wait for
        auto const start = uc_log::printer::Clock::now();
        f.check.check(f.hex.string(), false, f.reader(), f.emit, place);
        CHECK(f.said.states.size() == 1 && f.reads != 0
                && uc_log::printer::Clock::now() - start
                     < uc_log::printer::FirmwareCheck::buildIdWait,
              "build id: an image without its note - the flash compared at once, no wait");
    }
    {
        Fixture f{hexWithNote};
        f.flash[0] = std::byte{7};
        f.check.check(f.hex.string(), false, f.reader(), f.emit, place);
        CHECK(!f.check.gate(f.hex.string(), false, f.reader(), f.emit, place),
              "build id: the gate primed");
        auto const start = uc_log::printer::Clock::now();
        uc_log::printer::Clock::sleep_for(2100ms);
        auto const reads = f.reads;
        static_cast<void>(f.check.gate(f.hex.string(), false, f.reader(), f.emit, place));
        CHECK(f.said.states.size() == 2 && f.reads > reads,
              "build id: the gate's re-check (no reset behind it) ...");
        CHECK(uc_log::printer::Clock::now() - start < 2100ms + 100ms,
              "build id: ... compares the flash at once, no wait");
    }
}

// What waits for the reader (a flash, a reset, the stop) does not wait for the check: left in its wait for the build
// id and in front of every read of the flash, with nothing said and the last verdict kept.
void leftForAFlash() {
    static constexpr auto never = [] { return false; };
    {
        Fixture f{hexWithNote};   // no id comes: the wait would last buildIdWait
        f.check.check(f.hex.string(), false, f.reader(), f.emit, place, never);
        CHECK(f.said.states.size() == 1, "left: a check nothing waits for goes to its end");
        auto const reads = f.reads;
        auto const start = uc_log::printer::Clock::now();
        auto const due   = start + 100ms;
        f.check.check(f.hex.string(), false, f.reader(), f.emit, place, [&] {
            return uc_log::printer::Clock::now() >= due;
        });
        auto const took = uc_log::printer::Clock::now() - start;
        CHECK(took >= 100ms && took < 100ms + 2 * uc_log::printer::FirmwareCheck::buildIdPoll,
              "left: the wait for the build id ends where something waits");
        CHECK(f.reads == reads && f.said.states.size() == 1,
              "left: the flash is not read behind it, nothing is said");
        CHECK(f.check.get().state == f.said.states[0], "left: the last verdict stays");
    }
    {
        Fixture f{hexWithNote};
        f.bootWords(0x1234'5678U);
        f.check.check(f.hex.string(), false, f.reader(), f.emit, place, [] { return true; });
        CHECK(f.said.states.size() == 1 && f.said.states[0] == State::match,
              "left: an id that is there already is said all the same (it costs one read)");
    }
    {
        Fixture f;
        f.flash[0] = std::byte{7};
        f.check.check(f.hex.string(), false, f.reader(), f.emit);
        CHECK(!f.check.gate(f.hex.string(), false, f.reader(), f.emit), "left: a closed gate");
        auto const reads = f.reads;
        uc_log::printer::Clock::sleep_for(2100ms);
        CHECK(!f.check.gate(f.hex.string(), false, f.reader(), f.emit, {}, [] { return true; })
                && f.reads == reads && f.said.states.size() == 1,
              "left: the gate's re-check too - it stays closed");
    }
}

// A build of the same size that differs in its build id only: known by one read of the flash, the note's.
void otherBuildByOneRead() {
    Fixture f{hexWithNote};
    // a second segment far behind, which the target holds too: without the note first it is read first
    std::ofstream{f.hex} << ":020000041000EA\n"
                            ":1000000001020304040000001400000003000000CB\n"
                            ":10001000474E5500A0A1A2A3A4A5A6A7A8A9AAAB34\n"
                            ":08002000ACADAEAFB0B1B2B35C\n"
                            ":0400300000000000CC\n"
                            ":00000001FF\n";
    f.check.check(f.hex.string(), false, f.reader(), f.emit, place);
    CHECKF(f.said.states.size() == 1 && f.said.states[0] == State::different && f.reads == 1,
           "another build: the note's chunk first (%d reads)",
           f.reads);
}

// The vector table the core uses says which image runs, whatever the flash and the RAM hold: another image's (a RAM image
// over a matching flash, a loader in front of the build) is "different" - it was a match, and the log came decoded with
// the wrong strings - and the flash is not read for it. The build's own, its copy in RAM and none (a boot ROM) leave the
// verdict to the build id and the flash.
void otherImageRuns() {
    auto const holdsTheBuild = [](Fixture& f) {   // the hex file's bytes in the flash
        std::array<int, 40> const bytes{1,    2,    3,    4,    4,    0,    0,    0,    0x14, 0,
                                        0,    0,    3,    0,    0,    0,    0x47, 0x4E, 0x55, 0,
                                        0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9,
                                        0xAA, 0xAB, 0xAC, 0xAD, 0xAE, 0xAF, 0xB0, 0xB1, 0xB2, 0xB3};
        for(std::size_t i = 0; i != bytes.size(); ++i) {
            f.flash[i] = static_cast<std::byte>(bytes[i]);
        }
    };
    auto const verdict = [](Fixture& f) {
        f.check.check(f.hex.string(), false, f.reader(), f.emit, placeWithTable);
        return f.said.states.back();
    };
    {
        Fixture f{hexWithNote};
        holdsTheBuild(f);
        f.vtor     = ramTableAt;
        f.ramTable = {std::byte{0}, std::byte{0}, std::byte{4}, std::byte{0x20}};
        CHECK(verdict(f) == State::different && f.reads == 0 && f.said.errors[0]
                && f.said.texts[0].contains("does NOT run")
                && f.said.texts[0].contains("0x20001000") && f.said.texts[0].contains("0x10000000"),
              "a RAM image over a matching flash: different, by its table - no flash read");
        CHECK(!f.check.gate(f.hex.string(), false, f.reader(), f.emit, placeWithTable),
              "and the gate is closed");
        f.vtor = 0x1000'0000;   // the board was reset into its flash
        uc_log::printer::Clock::sleep_for(2100ms);
        CHECK(f.check.gate(f.hex.string(), false, f.reader(), f.emit, placeWithTable)
                && f.said.states.back() == State::match,
              "the build's own table: the gate opens at its next look");
    }
    {
        Fixture f{hexWithNote};
        f.bootWords(0x1234'5678U);
        f.vtor = 0x1000'8000;
        CHECK(verdict(f) == State::different && f.reads == 0,
              "a table elsewhere in the flash, the build's id left in RAM: different");
    }
    {
        Fixture    f{hexWithNote};
        int        looks = 0;
        auto const inner = f.reader();
        f.vtor           = 0x1000'8000;
        f.check.check(
          f.hex.string(),
          false,
          [&](std::uint32_t address, std::span<std::byte> out) {
              if(address == uc_log::printer::cortex_m::vtor && ++looks == 20) {
                  f.vtor = 0x1000'0000;
                  f.bootWords(0x1234'5678U);
              }
              return inner(address, out);
          },
          f.emit,
          placeWithTable);
        CHECK(f.said.states.size() == 1 && f.said.states[0] == State::match,
              "a loader that hands over within the wait: nothing said of it");
    }
    {
        // the same behind a boot of the build: its id is in the RAM already, the table alone is to come
        Fixture    f{hexWithNote};
        int        looks = 0;
        auto const inner = f.reader();
        f.bootWords(0x1234'5678U);
        f.vtor = 0x1000'8000;
        f.check.check(
          f.hex.string(),
          false,
          [&](std::uint32_t address, std::span<std::byte> out) {
              if(address == uc_log::printer::cortex_m::vtor && ++looks == 20) {
                  f.vtor = 0x1000'0000;
              }
              return inner(address, out);
          },
          f.emit,
          placeWithTable);
        CHECK(f.said.states.size() == 1 && f.said.states[0] == State::match && looks == 20,
              "and one in front of a build that ran before: nor of that");
    }
    {
        Fixture f{hexWithNote};
        f.bootWords(0x1234'5678U);
        f.vtor = 0x1000'0000;
        CHECK(verdict(f) == State::match && f.reads == 0, "the build's own table: its id decides");
    }
    {
        Fixture f{hexWithNote};
        f.bootWords(0x1234'5678U);
        f.vtor     = ramTableAt;
        f.ramTable = {std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}, std::byte{4}};
        CHECK(verdict(f) == State::match && f.reads == 0,
              "a table in RAM that begins as the build's: its copy");
    }
    {
        Fixture f{hexWithNote};
        holdsTheBuild(f);
        f.vtor = 0;
        CHECK(verdict(f) == State::match && f.reads != 0,
              "no table in use (a boot ROM runs): the flash is compared, as without this sign");
    }
}

// An image that lives in RAM, by its table and the build-id note in its constant data: it runs, another RAM image linked
// to the same address runs, the board was reset into its flash, nothing runs.
void ramImageThatRuns() {
    // the hex file's image at 0x20000000: 4 bytes, the note
    static constexpr char const* hexInRam
      = ":020000042000DA\n"
        ":1000000001020304040000001400000003000000CB\n"
        ":10001000474E5500A0A1A2A3A4A5A6A7A8A9AAAB34\n"
        ":08002000ACADAEAFB0B1B2B35C\n"
        ":00000001FF\n";
    static constexpr uc_log::printer::ImagePlaces places{
      .buildId = uc_log::printer::BuildIdPlace{.bootWords = ramBase + 0x2000, .note = ramBase + 4},
      .vectors = uc_log::printer::VectorTables{.boot = ramBase}
    };
    std::array<std::byte, 40> ram{};
    std::uint32_t             vtor   = ramBase;
    auto const                reader = [&](std::uint32_t address, std::span<std::byte> out) {
        uc_log::printer::Clock::sleep_for(1ms);
        if(address == uc_log::printer::cortex_m::vtor) {
            for(std::size_t i = 0; i != out.size(); ++i) {
                out[i] = static_cast<std::byte>((vtor >> (8 * i)) & 0xFFU);
            }
            return true;
        }
        if(address < ramBase || address - ramBase + out.size() > ram.size()) { return false; }
        std::ranges::copy(std::span{ram}.subspan(address - ramBase, out.size()), out.begin());
        return true;
    };
    std::array<int, 28> const note{1,    2,    3,    4,    4,    0,    0,    0,    0x14, 0,
                                   0,    0,    3,    0,    0,    0,    0x47, 0x4E, 0x55, 0,
                                   0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7};
    for(std::size_t i = 0; i != note.size(); ++i) { ram[i] = static_cast<std::byte>(note[i]); }
    Fixture    f{hexInRam};
    auto const verdict = [&] {
        f.check.check(f.hex.string(), true, reader, f.emit, places);
        return f.said.states.back();
    };
    CHECK(verdict() == State::match && !f.said.errors.back()
            && f.said.texts.back().contains("RAM image"),
          "a RAM image that runs: a match");
    ram[27] = std::byte{0};
    CHECK(verdict() == State::different && f.said.errors.back()
            && f.said.texts.back().contains("does NOT run"),
          "another RAM image at the same address: different");
    ram[27] = std::byte{0xA7};
    vtor    = 0x1000'0000;
    CHECK(verdict() == State::different,
          "the flash's image runs, the RAM image's bytes left: different");
    vtor = 0;
    CHECK(verdict() == State::unchecked && f.said.texts.back().contains("no image runs"),
          "nothing runs: not checked, and why");
}
}   // namespace

int main(int    argc,
         char** argv) {
    uc_log::printer::VirtualTime const virtualTime;
    return uc_log::test::run(argc,
                             argv,
                             {
                               {  "matchAndDifferent",   matchAndDifferent},
                               {           "ramImage",            ramImage},
                               {               "gate",                gate},
                               {            "buildId",             buildId},
                               {       "buildIdLater",        buildIdLater},
                               {      "leftForAFlash",       leftForAFlash},
                               {"otherBuildByOneRead", otherBuildByOneRead},
                               {     "otherImageRuns",      otherImageRuns},
                               {   "ramImageThatRuns",    ramImageThatRuns},
    });
}
