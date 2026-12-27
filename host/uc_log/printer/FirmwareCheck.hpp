#pragma once

#include "uc_log/detail/BuildId.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/ControlProtocol.hpp"
#include "uc_log/printer/HexImage.hpp"
#include "uc_log/printer/Le32.hpp"
#include "uc_log/printer/LogFormat.hpp"
#include "uc_log/printer/RunningImage.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <fstream>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>

namespace uc_log::printer {

// Does the board run the build whose strings decode the log? Checked at each session start.
struct FirmwareCheck {
    using Clock = printer::Clock;
    using State = control::FirmwareState;
    std::mutex             mutex;
    control::FirmwareCheck summary{};
    /// --flash_uncached_offset: the image is compared through the flash's uncached alias (address + offset), so the
    /// verdict is about the flash, not a cache line; the cached view is compared too, and a line that differs from
    /// flash is said as an error of its own (the target runs code that is not in its flash).
    std::uint32_t uncachedOffset{};

    /// How long the session start's check waits for the image's build id in RAM before it compares the flash, and how
    /// often it looks (RAM only). Behind a reset the image copies its id in its start-up, before its constructors and
    /// before the chip's late clock set-up, in which an RP2350 image switches its flash's XIP read mode: a read of the
    /// flash window that went through that switch left the image in lockup (2 of ~90 reads of 4 KiB made 12-40 ms
    /// behind the reset, both 15-18 ms behind it). Waiting for the id keeps the check off the flash for the image it
    /// names; another image's flash is compared once the wait is over, long behind its start-up.
    static constexpr std::chrono::milliseconds buildIdWait{1000};
    static constexpr std::chrono::milliseconds buildIdPoll{10};

    /// `places`: where the build tells whether it runs (RunningImage.hpp). A core that uses another image's vector table
    /// runs another image, whatever the flash holds: that is the verdict, with no look at the flash. Else the RAM copy
    /// of the build id equal to the hex file's note is a match, with no look at the flash either (detail/BuildId.hpp);
    /// anything else compares the flash. `waitForId`: a check behind a reset (a session's start) waits buildIdWait for
    /// both first - the image is in its start-up, a loader in front of it may still run. `ramImage`: the image lives in
    /// RAM, which changes as it runs - there is no flash to compare (checkRamImage). `leave` (empty: never) is asked
    /// before every read and in that wait: true leaves the check at once - nothing is said and the last check's summary
    /// stays. (emit's third argument says whether the text is an error.)
    template<typename ReadF,
             typename EmitF>
    void run(std::string const&           hexFile,
             bool                         ramImage,
             ReadF&&                      read,
             EmitF&&                      emit,
             ImagePlaces const&           places,
             std::function<bool()> const& leave,
             bool                         waitForId = false) {
        using printer::ImageCheck;
        std::string            text;
        bool                   isError = true;
        control::FirmwareCheck state{};
        std::ifstream          file{hexFile};
        auto const image = file ? printer::parseIntelHex(file)
                                : std::unexpected{fmt::format("cannot open {:?}", hexFile)};
        if(!image) {
            text = fmt::format("firmware not checked: {}", image.error());
        } else if(auto const running = waitForId
                                       ? awaitRunning(*image, ramImage, read, places, leave)
                                       : lookAt(*image, read, places);
                  running.table == TableInUse::another && places.vectors)
        {
            if(leave && leave()) { return; }
            auto const crc = printer::imageCrc(*image);
            state          = {.state = State::different, .build = crc};
            text           = fmt::format(
              "⚠ the target does NOT run {} (build {:08x}, built {}): the image that runs has its "
              "vector table at {:#010x}, this build at {:#010x} - this log is decoded with the "
              "wrong strings; flash the target (a loader in front of the build hands over by "
              "itself)",
              hexFile,
              crc,
              builtAt(hexFile),
              running.vtor,
              places.vectors->boot);
        } else if(ramImage) {
            state   = checkRamImage(hexFile, *image, read, places, running.table, text);
            isError = state.state == State::different;
        } else if(running.id) {
            auto const crc = printer::imageCrc(*image);
            state          = {.state = State::match, .build = crc};
            isError        = false;
            text
              = fmt::format("firmware matches {} (build {:08x}, build id {:02x} in RAM, built {})",
                            hexFile,
                            crc,
                            fmt::join(*running.id, ""),
                            builtAt(hexFile));
        } else {
            auto const crc  = printer::imageCrc(*image);
            auto const both = printer::checkFlash(
              *image,
              read,
              uncachedOffset,
              {.firstAt = places.buildId ? std::optional{places.buildId->note} : std::nullopt,
               .leave   = leave});
            if(both.left()) { return; }
            auto const& check = both.flash;
            auto const  built = builtAt(hexFile);
            if(both.cacheDiffers()) {
                state = {.state = State::match, .build = crc};
                text  = fmt::format(
                  "⚠ the flash holds {} (build {:08x}), but the target's flash cache does not: "
                  "a difference at "
                  "{:#010x} - the target runs code that is not in its flash (a cache line filled "
                  "during a reset of "
                  "one core); a reset of the cache or a flush clears it",
                  hexFile,
                  crc,
                  both.cached.firstDifference);
            } else if(check.result == ImageCheck::Result::match) {
                state   = {.state = State::match, .build = crc};
                isError = false;
                text
                  = fmt::format("firmware matches {} (build {:08x}, {} bytes compared, built {})",
                                hexFile,
                                crc,
                                check.comparedBytes,
                                built);
            } else if(check.result == ImageCheck::Result::different) {
                state = {.state = State::different, .build = crc};
                text  = fmt::format(
                  "⚠ the target does NOT run {} (build {:08x}, built {}): a "
                  "difference at {:#010x} - this log is decoded with the wrong "
                  "strings; flash the target",
                  hexFile,
                  crc,
                  built,
                  check.firstDifference);
            } else {
                state = {.state = State::unchecked, .build = crc};
                text  = fmt::format("firmware not checked: {}", check.error);
            }
        }
        {
            std::scoped_lock<std::mutex> const lock{mutex};
            summary = state;
        }
        emit(state.state, text, isError);
    }

    // the hex file's time, as the messages say it
    static std::string builtAt(std::string const& hexFile) {
        std::error_code ec;
        auto const      written = std::filesystem::last_write_time(hexFile, ec);
        return ec ? std::string{"?"}
                  : printer::logformat::toIso8601Utc(
                      std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                        std::chrono::file_clock::to_sys(written)));
    }

    // What the target says of the image that runs.
    struct Running {
        std::optional<BuildId>
          id{};   // the build id in RAM, when it is the hex file's (runningBuildId)
        /// Never TableInUse::inRam: a table in RAM is the build's or another's by its first words, or unknown.
        TableInUse    table{TableInUse::unknown};
        std::uint32_t vtor{};   // as read, for `table`
    };

    template<typename ReadF>
    static Running lookAt(std::span<HexSegment const> image,
                          ReadF&                      read,
                          ImagePlaces const&          places) {
        Running running{.id = runningBuildId(image, read, places.buildId)};
        if(!places.vectors) { return running; }
        auto const vtor = readWord(read, cortex_m::vtor);
        running.table   = tableInUse(vtor, places.vectors);
        running.vtor    = vtor.value_or(0);
        if(running.table == TableInUse::inRam) {
            running.table = tableInRam(image, read, *places.vectors, running.vtor);
        }
        return running;
    }

    // lookAt, asked again every buildIdPoll for buildIdWait - until `leave` - while what an image shows once its start-up
    // is through is not there: its build id, where the hex file has one, and a vector table that is not another image's. An
    // image that lives in RAM is told by its table alone (checkRamImage).
    template<typename ReadF>
    static Running awaitRunning(std::span<HexSegment const>  image,
                                bool                         ramImage,
                                ReadF&                       read,
                                ImagePlaces const&           places,
                                std::function<bool()> const& leave) {
        auto       running = lookAt(image, read, places);
        bool const hasId   = !ramImage && places.buildId && buildIdOf(image, places.buildId->note);
        auto const toCome  = [&] {
            return (hasId && !running.id) || running.table == TableInUse::another
                || (ramImage && running.table == TableInUse::none);
        };
        auto const until = Clock::now() + buildIdWait;
        while(toCome() && Clock::now() < until && !(leave && leave())) {
            Clock::sleep_for(buildIdPoll);
            running = lookAt(image, read, places);
        }
        return running;
    }

    // An image that lives in RAM: the core uses its vector table (the caller has seen that it is not another's) and the
    // build-id note in its constant data is the hex file's. RAM images are linked to the same address, and what one left
    // stays in RAM behind a reset into the flash: neither says it alone. `text`: what is said of it.
    template<typename ReadF>
    static control::FirmwareCheck checkRamImage(std::string const&          hexFile,
                                                std::span<HexSegment const> image,
                                                ReadF&                      read,
                                                ImagePlaces const&          places,
                                                TableInUse                  table,
                                                std::string&                text) {
        auto const crc    = printer::imageCrc(image);
        auto const noteAt = places.buildId ? places.buildId->note : 0U;   // read only with a `want`
        auto const want   = places.buildId ? buildIdNoteOf(image, noteAt)
                                           : std::optional<std::span<std::byte const>>{};
        std::array<std::byte, uc_log::Detail::buildIdHashAt + uc_log::Detail::buildIdBytes> note{};
        if(table != TableInUse::ours || !want || !read(noteAt, std::span{note})) {
            text = fmt::format(
              "firmware not checked: {} is a RAM image (build {:08x}), and RAM "
              "changes as it runs{}",
              hexFile,
              crc,
              table == TableInUse::none ? " - no image runs now: the core uses no vector table"
                                        : "");
            return {.state = State::unchecked, .build = crc};
        }
        if(std::ranges::equal(note, *want)) {
            text = fmt::format(
              "firmware matches {} (a RAM image, build {:08x}, its build id in RAM, built {})",
              hexFile,
              crc,
              builtAt(hexFile));
            return {.state = State::match, .build = crc};
        }
        text = fmt::format(
          "⚠ the target does NOT run {} (a RAM image, build {:08x}, built {}): "
          "its build id is not in RAM at {:#010x} - this log is decoded with the "
          "wrong strings; flash the target",
          hexFile,
          crc,
          builtAt(hexFile),
          noteAt);
        return {.state = State::different, .build = crc};
    }

    // The build id the running image put into RAM, when it is the hex file's; nullopt: not known to be (no place, no
    // note in the hex file, a read that failed, an epoch odd, another or no id: buildIdIn).
    template<typename ReadF>
    static std::optional<BuildId> runningBuildId(std::span<HexSegment const>        image,
                                                 ReadF&                             read,
                                                 std::optional<BuildIdPlace> const& buildId) {
        if(!buildId) { return std::nullopt; }
        auto const expected = buildIdOf(image, buildId->note);
        if(!expected) { return std::nullopt; }
        std::array<std::byte, bootWordsBytes> words{};
        if(!read(buildId->bootWords, std::span{words})) { return std::nullopt; }
        return buildIdIn(words) == expected ? expected : std::nullopt;
    }

    // The table in RAM the core uses at `at`: the build's own copy when it begins with the words of the build's (the
    // initial stack pointer and the reset vector), another image's when it does not.
    template<typename ReadF>
    static TableInUse tableInRam(std::span<HexSegment const> image,
                                 ReadF&                      read,
                                 VectorTables const&         vectors,
                                 std::uint32_t               at) {
        std::array<std::byte, 8> words{};
        auto const               want = imageBytes(image, vectors.boot, words.size());
        if(!want || !read(at, std::span{words})) { return TableInUse::unknown; }
        return std::ranges::equal(words, *want) ? TableInUse::ours : TableInUse::another;
    }

    template<typename ReadF>
    static std::optional<std::uint32_t> readWord(ReadF&        read,
                                                 std::uint32_t address) {
        std::array<std::byte, 4> word{};
        return read(address, std::span{word}) ? std::optional{le32(word)} : std::nullopt;
    }

    control::FirmwareCheck get() {
        std::scoped_lock<std::mutex> const lock{mutex};
        return summary;
    }

    /// The verdict of who looked elsewhere: the target runs the build before the hex file's (printer/KeptBuild.hpp).
    void set(control::FirmwareCheck const& found) {
        std::scoped_lock<std::mutex> const lock{mutex};
        summary = found;
    }

    // what a check found: the TUI's badge, and the text as a status message (an error when it is one)
    using EmitF = std::function<void(State, std::string const&, bool)>;

    /// At each session start. `leave`: run()'s.
    template<typename ReadF>
    void check(std::string const&           hexFile,
               bool                         ramImage,
               ReadF&&                      read,
               EmitF const&                 emit,
               ImagePlaces const&           places = {},
               std::function<bool()> const& leave  = {}) {
        run(hexFile, ramImage, std::forward<ReadF>(read), emit, places, leave, true);
        gateHexTime_.reset();
    }

    /// The decode gate: open unless the target runs another image. Checked again whenever the hex file changes (a
    /// rebuild that matches what runs), and every gateRecheck while "different": a flash read can be wrong for a moment
    /// (a chip whose boot stage is still setting up the flash interface), and a gate closed on such a read would hold
    /// the log for good. A cached view that stays wrong is a cache line filled during a reset of one core
    /// (--flash_uncached_offset).
    template<typename ReadF>
    bool gate(std::string const&           hexFile,
              bool                         ramImage,
              ReadF&&                      read,
              EmitF const&                 emit,
              ImagePlaces const&           places = {},
              std::function<bool()> const& leave  = {}) {
        static constexpr auto gateRecheck = std::chrono::seconds{2};
        auto const            now         = Clock::now();
        std::error_code       ec;
        auto const            written = std::filesystem::last_write_time(hexFile, ec);
        bool const            first   = !gateHexTime_;
        bool const            changed = !ec && (first || *gateHexTime_ != written);
        bool const due = get().state == State::different && now >= gateLastCheck_ + gateRecheck;
        if(!ec) { gateHexTime_ = written; }
        if(first) { gateLastCheck_ = now; }
        if(!first && (changed || due)) {
            gateLastCheck_ = now;
            run(hexFile, ramImage, std::forward<ReadF>(read), emit, places, leave);
        }
        return get().state != State::different;
    }

private:
    // the gate's own (the reader thread's): the hex file's time at the last look, and when it last checked
    std::optional<std::filesystem::file_time_type> gateHexTime_;
    Clock::time_point                              gateLastCheck_{};
};

}   // namespace uc_log::printer
