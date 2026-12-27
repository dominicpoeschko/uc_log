#pragma once

// Boots nobody read, counted exactly. The image counts its boots that logged (detail/RttEpoch.hpp: uc_log's first
// record of a boot moves the count, 16 bits, in the word after the RTT epoch). The RTT epoch cannot be used for this:
// it moves at every start, also one that never logs (the J-Link DLL parks an RP2040 before main). Between two looks of the printer, the boots that logged and were not read are the counter's delta
// minus the boot it read. Exact while the image stays and RAM keeps the word; a power-on (RAM undefined) or a download
// over that RAM gives a delta that cannot be counted from - said as such.
//
// When a boot is settled:
// - start(): a session begins - the first look sets where counting starts (boots before the printer are not its);
// - bytesRead(): the session reads its boot's first bytes - every boot before it is settled, and it is the read one;
//   notRead() takes that back when the session ended without a line of it (a probe failure dropped the bytes);
// - restart(): the printer's own download wrote over the target's RAM (J-Link's flash loader runs there and does not
//   always put back what it found) - no count from before it compares with one after it: counting starts again;
// - replacing(): the printer's own flash or reset replaces the boot - every boot up to now is settled.
// The read boot's own count - the count its first record left - is what bytesRead() settles with. The reader knows it
// from the count's words as the boot's session began, read with the RTT epoch (reader/BootCount.hpp): the boot had
// logged then (its mark in the word: that count), or its first record counts it next (one more). Exact also where a
// boot's bytes come late - a debug probe that read on for the printer while it was away, or in an announced reset's
// pause, while the target booted on: the count read with the bytes is a LATER boot's then. Which boot is which is in
// the word's low half (the mark: that boot's RTT epoch, low 16 bits): a boot not after the one settled last (the
// epoch only grows, 2^15 starts of margin in its low half) settles nothing - read again, or before the printer's
// start. A second session on the same boot settles nothing either.

#include "uc_log/detail/RttEpoch.hpp"

#include <cstdint>
#include <optional>
#include <variant>

namespace uc_log::printer {

class BootLedger {
public:
    /// The count is 16 bits (it shares its word with the epoch's low half); a delta beyond this, or one that went back,
    /// is not counted.
    using Count = std::uint16_t;
    /// The low half of a boot's RTT epoch: the mark in the count's word of the boot that moved it last.
    using Mark                                       = std::uint16_t;
    static constexpr std::uint32_t maxCountableBoots = 30'000;

    /// `boots` boots that logged ran unread between counter values `from` and `to`; `replacing`: settled by the
    /// printer's own flash or reset.
    struct Unread {
        std::uint32_t boots;
        std::uint32_t from;
        std::uint32_t to;
        bool          replacing;
    };

    /// The counter moved from `from` to `to` by more than can be counted.
    struct Uncountable {
        std::uint32_t from;
        std::uint32_t to;
    };

    using Verdict = std::variant<std::monostate, Unread, Uncountable>;

    /// A boot whose lines are in a log: its RTT epoch, and the count's word as its first record left it. Kept across
    /// printers (uc_log/probe/PlaceKeeper.hpp), so that the next one says what passed while none was there.
    struct ReadBoot {
        std::uint32_t epoch{};
        std::uint32_t logged{};
        bool          operator==(ReadBoot const&) const = default;

        /// The boot of epoch `epoch`, from the count's words as its session began: one more where it had not logged
        /// then; 1 where the words do not match each other - this boot starts the count again.
        static constexpr ReadBoot of(std::uint32_t epoch,
                                     std::uint32_t logged,
                                     std::uint32_t check) {
            return {.epoch  = epoch,
                    .logged = uc_log::Detail::countedBoot(
                      uc_log::Detail::keptLogged(logged, check).value_or(0),
                      epoch)};
        }

        [[nodiscard]] constexpr Count count() const { return static_cast<Count>(logged >> 16U); }

        [[nodiscard]] constexpr Mark mark() const { return static_cast<Mark>(logged & 0xFFFFU); }

        /// Whether the count went on from `before` to this boot with nothing lost: every boot that logged moved the epoch
        /// by two at least, and not by more than the marks tell apart. RAM that was not kept has another epoch.
        [[nodiscard]] constexpr bool follows(ReadBoot const& before) const {
            auto const boots
              = static_cast<std::int16_t>(static_cast<Count>(count() - before.count()));
            auto const moved = epoch - before.epoch;
            // (the place's first boot had perhaps not logged: the count before it then)
            if(moved == 0) { return boots == 0 || boots == 1; }
            return boots > 0 && moved < mostStarts
                && moved + 2U >= 2U * static_cast<std::uint32_t>(boots);
        }

        /// Whether a boot behind `before` found the count's RAM not kept and started it again, as the words at the
        /// beginning of the session of epoch `epoch` say.
        static constexpr bool restartedSince(ReadBoot const& before,
                                             std::uint32_t   epoch,
                                             std::uint32_t   logged,
                                             std::uint32_t   check) {
            return epoch != before.epoch && logged != before.logged && check != ~logged;
        }

        /// The boots that logged between `before` and this one, which nobody read.
        [[nodiscard]] constexpr Verdict unreadSince(ReadBoot const& before) const {
            if(!follows(before)) { return Uncountable{.from = before.count(), .to = count()}; }
            auto const last = static_cast<Count>(count() - 1U);
            if(epoch == before.epoch || last == before.count()) { return {}; }
            return Unread{.boots     = static_cast<Count>(last - before.count()),
                          .from      = before.count(),
                          .to        = last,
                          .replacing = false};
        }

    private:
        // the marks are the epoch's low half, and a later one is told from an earlier one by half their range
        static constexpr std::uint32_t mostStarts{0x8000};
    };

    /// A session begins on the image whose count is at `address` and reads `logged` now. The count's place is the
    /// same in every image of a board (its own section, first in the RAM); a count found elsewhere than before (an
    /// image of another layout) cannot be compared with the one before: how many boots passed is said as unknown,
    /// never as 0.
    /// `mark`: of the boot that moved the count last (it is settled with it).
    Verdict start(std::uint32_t address,
                  Count         logged,
                  Mark          mark) {
        if(settled_ && address_ == address) { return {}; }
        Verdict verdict;
        if(settled_) { verdict = Uncountable{*settled_, logged}; }
        address_ = address;
        settled_ = logged;
        read_    = mark;
        return verdict;
    }

    /// The session's first bytes, of the boot marked `boot` whose own count is `own`: every boot before it is settled,
    /// it is the read one. Nothing for a boot not after the one settled last.
    Verdict bytesRead(Count own,
                      Mark  boot) {
        if(!settled_ || !after(boot)) { return {}; }
        undo_ = Undo{.settled = *settled_, .read = read_};
        read_ = boot;
        return settle(*settled_, static_cast<Count>(own - 1U), false, own);
    }

    /// The same where the read boot's own count is not known (its words were not read whole at its session's start):
    /// the count reads `logged` now, moved last by the boot marked `mark`. The same boot: that is its own. A later one
    /// (the bytes came late): taken as the next boot after those settled where the count says one is unsettled - the
    /// boots it skips are settled with the next count read whole.
    Verdict bytesRead(Count logged,
                      Mark  mark,
                      Mark  boot) {
        if(mark == boot) { return bytesRead(logged, boot); }
        if(!settled_ || !after(boot)) { return {}; }
        undo_.reset();
        read_            = boot;
        auto const below = static_cast<std::int16_t>(static_cast<Count>(logged - 1U - *settled_));
        if(below > 0) { settled_ = static_cast<Count>(*settled_ + 1U); }
        return {};
    }

    /// The boot bytesRead(`own`, ...) settled as read left no line (its session ended on a probe failure, the bytes
    /// dropped): it counts as unread again, at the next settlement - also one whose bytes came late.
    void notRead(Count own) {
        if(settled_ != own || !undo_) { return; }
        settled_ = static_cast<Count>(own - 1U);
        read_    = undo_->read;
        undo_.reset();
    }

    /// The printer's own download is done: counting starts again at the next session (replacing() settled what came
    /// before it).
    void restart() {
        settled_.reset();
        undo_.reset();
    }

    /// The printer's own flash or reset replaces the running boot; the count at `address` reads `logged`, moved by
    /// the boot marked `mark` (settled with it: its bytes handed out late are not read again).
    Verdict replacing(std::uint32_t address,
                      Count         logged,
                      Mark          mark) {
        if(!settled_) { return {}; }
        if(
          address
          != address_) {   // the files already describe another image: this one's count is not there
            Verdict const verdict = Uncountable{*settled_, logged};
            restart();
            return verdict;
        }
        read_ = mark;
        undo_.reset();
        return settle(*settled_, logged, true, logged);
    }

private:
    // the boot marked `boot` is after the one settled last (or none is known)
    [[nodiscard]] bool after(Mark boot) const {
        return !read_ || static_cast<std::int16_t>(static_cast<Mark>(boot - *read_)) > 0;
    }

    // every boot in (from, upTo] that logged is unread (from: settled_); settled_ goes to `next`
    Verdict settle(Count from,
                   Count upTo,
                   bool  isReplacing,
                   Count next) {
        auto const delta
          = static_cast<std::int16_t>(static_cast<Count>(upTo - from));   // modulo 2^16
        Verdict verdict;
        if(delta > static_cast<std::int32_t>(maxCountableBoots) || delta < -1) {
            verdict = Uncountable{from, upTo};
        } else if(delta > 0) {
            verdict = Unread{static_cast<std::uint32_t>(delta), from, upTo, isReplacing};
        }
        // -1: the boot read is the one settled already - nothing to settle
        if(delta >= 0 || delta < -1) { settled_ = next; }
        return verdict;
    }

    std::optional<std::uint32_t> address_;
    std::optional<Count>         settled_;   // every boot up to this count is accounted for
    std::optional<Mark>
      read_;   // the boot whose count settled_ took last: read, or settled with it

    // what the last bytesRead() with a known count moved, for notRead()
    struct Undo {
        Count               settled;
        std::optional<Mark> read;
    };

    std::optional<Undo> undo_;
};

}   // namespace uc_log::printer
