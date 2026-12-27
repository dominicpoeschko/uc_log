#pragma once

// The reader's count of the boots nobody read (printer/BootLedger.hpp has the bookkeeping and when a boot is settled):
// it reads the image's count of boots that logged (ImageSource::loggedBoots; detail/RttEpoch.hpp: bits 31:16 of its
// word, the next word its check), settles the ledger at a session start, a session's first bytes and before the
// printer's own flash or reset, and says what it finds - a status error and ReaderSink::unreadBoots for boots that
// passed unread, ReaderSink::bootCountRestart when the count starts again. Included only by RttReaderImpl.hpp.

#include "uc_log/detail/Lifetimebound.hpp"
#include "uc_log/detail/RttEpoch.hpp"
#include "uc_log/printer/BootLedger.hpp"
#include "uc_log/printer/Le32.hpp"
#include "uc_log/printer/MessageLog.hpp"
#include "uc_log/printer/RttSource.hpp"

#include <cstdint>
#include <fmt/format.h>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace uc_log::printer::reader {

template<typename TransportT>
class BootCount {
public:
    using Ledger   = uc_log::printer::BootLedger;
    using Count    = Ledger::Count;
    using ReadBoot = Ledger::ReadBoot;

    /// `address`: ImageSource::loggedBoots; `unreadBoots`, `restarted`: ReaderSink::unreadBoots, bootCountRestart
    BootCount(MessageLog& messages                                 UC_LOG_LIFETIMEBOUND,
              std::function<std::optional<std::uint32_t>()> const& address,
              std::function<void(std::uint32_t,
                                 std::uint32_t,
                                 std::uint32_t)> const&            unreadBoots,
              std::function<void(std::string_view)> const&         restarted)
      : messages_{messages}
      , address_{address}
      , unreadBoots_{unreadBoots}
      , restarted_{restarted} {}

    /// The last boot whose lines are in the log, as the printer before this one left it: counting goes on from there
    /// with the first boot read (the boots a probe kept for that printer come first, each with its own count; the count
    /// in the target now is the newest boot's).
    void goesOnBehind(ReadBoot const& before) {
        before_ = before;
        lostCountSaid_
          = before.logged;   // (where that boot started the count again: it is said already)
    }

    /// A boot read out of what a killed printer had received (uc_log/probe/Replay.hpp) - its epoch, and the count's
    /// words as its session began -, the one read before it being `before`: the boots between them are said.
    void replayed(ReadBoot const&                      before,
                  std::uint32_t                        epoch,
                  uc_log::printer::SessionBoots const& boots) {
        if(!address_ || !address_()) { return; }   // an image that does not count
        if(ReadBoot::restartedSince(before, epoch, boots.logged, boots.check)) {
            sayRestarted(ramNotKept);
            return;
        }
        sayUnread(ReadBoot::of(epoch, boots.logged, boots.check).unreadSince(before));
    }

    /// A session begins on the RTT epoch `epoch` (RttSource::sessionEpoch; nullopt: none fences it): the first look
    /// sets where counting starts, unless it goes on from a printer before. The count's words as the session began,
    /// for its boot's own count: `boots` where the source read them with the epoch (a probe's pump), else read here -
    /// kept where the epoch is still the session's.
    void sessionStart(TransportT&                                  jlink,
                      std::optional<std::uint32_t>                 epoch,
                      std::optional<uc_log::printer::SessionBoots> boots) {
        startWords_.reset();
        if(auto const logged = read(jlink); logged && !before_) {
            sayUnread(ledger_.start(logged->address, logged->count, logged->mark));
        }
        if(!epoch) { return; }
        if(!boots) { boots = wordsAt(jlink, *epoch); }
        if(boots) { startWords_ = StartWords{.epoch = *epoch, .boots = *boots}; }
    }

    /// The session's first bytes: its boot logged and is read - the boots before it that logged and nobody read are
    /// said now, ahead of this boot's lines. `epoch`: the RTT epoch of the boot whose bytes they are
    /// (RttSource::sessionEpoch, as it stands at the first bytes: a probe's place may begin at the next session);
    /// nullopt: unknown, the count is taken as that boot's (a reader of the running target's rings). `boots`:
    /// RttSource::sessionBoots then. Its own count is the one its first record left (from the words as its session
    /// began); the count read now only where those are not known - a later boot's where the bytes came late. The own
    /// count, for notRead; nullopt where it is not known.
    std::optional<Count> bootRead(TransportT&                                  jlink,
                                  std::optional<std::uint32_t>                 epoch,
                                  std::optional<uc_log::printer::SessionBoots> boots) {
        if(epoch && !boots && startWords_ && startWords_->epoch == *epoch) {
            boots = startWords_->boots;
        }
        if(epoch && boots) {
            goOn(*epoch, *boots);
            if(auto const own = ownCount(*epoch, *boots)) {
                // the count read now only for what it says beyond (a restart, a junk word)
                static_cast<void>(read(jlink));
                sayUnread(ledger_.bytesRead(*own, static_cast<Ledger::Mark>(*epoch & 0xFFFFU)));
                return own;
            }
        }
        auto const logged = read(jlink);
        if(!logged) { return std::nullopt; }
        auto const boot = epoch ? static_cast<Ledger::Mark>(*epoch & 0xFFFFU) : logged->mark;
        sayUnread(ledger_.bytesRead(logged->count, logged->mark, boot));
        if(boot != logged->mark) { return std::nullopt; }
        return logged->count;
    }

    /// The count the first record of the boot of RTT epoch `epoch` leaves, from the words `boots` as its session
    /// began: theirs where the boot had logged then (its mark), one more where it had not; nullopt where they do not
    /// match their check - not kept (the count starts again with this boot, nothing to count from), or read in the
    /// middle of a boot's write of them.
    static constexpr std::optional<Count> ownCount(std::uint32_t                        epoch,
                                                   uc_log::printer::SessionBoots const& boots) {
        auto const kept = uc_log::Detail::keptLogged(boots.logged, boots.check);
        if(!kept) { return std::nullopt; }
        return static_cast<Count>(uc_log::Detail::countedBoot(*kept, epoch) >> 16U);
    }

    /// The boot bootRead() gave `count` for left no line after all (Ledger::notRead).
    void notRead(Count count) { ledger_.notRead(count); }

    /// Before the printer's own flash or reset: the boot it replaces is settled (counted if it logged and nobody read
    /// it).
    void beforeReplacing(TransportT& jlink) {
        replaced_.reset();
        if(auto const logged = read(jlink)) {
            sayUnread(ledger_.replacing(logged->address, logged->count, logged->mark));
            replaced_ = logged->count;
        }
    }

    /// After the printer's own download the count starts again (Ledger::restart): said, and handed to
    /// ReaderSink::bootCountRestart (the printer writes it into the log as a row, so a reader of the log restarts its
    /// count too). Where this printer read no boot yet, the one the printer before it read last (goesOnBehind) is in front
    /// of the download as well, and what the count did since is said as it is: whether anybody read those boots, or whose
    /// image they ran, is not known here.
    void restartAfterDownload() {
        ledger_.restart();
        if(auto const before = std::exchange(before_, std::nullopt);
           before && replaced_ && *replaced_ != before->count())
        {
            messages_.status(
              fmt::format("the printer's download replaced the image: the boots that logged before "
                          "it ({} -> {}) are not in this log",
                          before->count(),
                          *replaced_));
        }
        replaced_.reset();
        constexpr std::string_view why{"the printer's download wrote over the target's RAM"};
        resetCause_ = std::string{why};   // what a boot behind it that finds its count lost found
        sayRestarted(why);
    }

    /// The chip was reset by `cause` (the printer's own reset, a Kvasir probe freeing a stuck target): a count the
    /// next boot finds not kept is named by it. The first cause since the last count read whole is the one - the RAM
    /// was lost there; a count read whole spends it (one that was kept: the reset lost nothing).
    void resetBy(std::string cause) {
        if(!resetCause_) { resetCause_ = std::move(cause); }
    }

private:
    static constexpr std::string_view ramNotKept{
      "the target's RAM was not kept (a watchdog reboot, a power-on, a download by another tool)"};

    // The first boot read behind a printer before this one (goesOnBehind): the ledger begins at the boot that one read
    // last - or, where the count did not go on from it, at this one, which is said.
    void goOn(std::uint32_t                        epoch,
              uc_log::printer::SessionBoots const& boots) {
        auto const address = address_ ? address_() : std::nullopt;
        if(!before_ || !address) { return; }
        auto const before = *before_;
        before_.reset();
        auto const now = ReadBoot::of(epoch, boots.logged, boots.check);
        if(ReadBoot::restartedSince(before, epoch, boots.logged, boots.check)) {
            // (the word its first record leaves, which read() may find only then)
            lostCountSaid_ = uc_log::Detail::countedBoot(0, epoch);
            sayRestarted(ramNotKept);
        } else if(now.follows(before)) {
            static_cast<void>(ledger_.start(*address, before.count(), before.mark()));
            return;
        } else {
            sayUnread(now.unreadSince(before));
        }
        static_cast<void>(ledger_.start(*address, now.count(), now.mark()));
    }

    void sayRestarted(std::string_view why) {
        messages_.status(fmt::format("the count of boots that logged starts again: {}", why));
        if(restarted_) { restarted_(why); }
    }

    // the count's words as a session began, with its epoch
    struct StartWords {
        std::uint32_t                 epoch;
        uc_log::printer::SessionBoots boots;
    };

    // the count's words behind the epoch word, read with it; nullopt: unreadable, or the epoch is not `epoch` any more
    std::optional<uc_log::printer::SessionBoots> wordsAt(TransportT&   jlink,
                                                         std::uint32_t epoch) {
        auto const address = address_ ? address_() : std::nullopt;
        if(!address) { return std::nullopt; }
        auto const at     = *address - uc_log::Detail::loggedBootsOffset;
        auto const now    = uc_log::printer::tryReadWord(jlink, at);
        auto const logged = uc_log::printer::tryReadWord(jlink, *address);
        auto const check  = uc_log::printer::tryReadWord(jlink, *address + 4);
        auto const after  = uc_log::printer::tryReadWord(jlink, at);
        if(!now || !logged || !check || *now != epoch || after != now) { return std::nullopt; }
        return uc_log::printer::SessionBoots{.logged = *logged, .check = *check};
    }

    struct Logged {
        std::uint32_t address;   // the count's
        Count         count;     // bits 31:16 of its word
        Ledger::Mark  mark;      // bits 15:0: the boot that moved it last
    };

    // the count now; nullopt: none, or unreadable
    std::optional<Logged> read(TransportT& jlink) {
        auto const address = address_ ? address_() : std::nullopt;
        if(!address) { return std::nullopt; }
        auto const value = uc_log::printer::tryReadWord(jlink, *address);
        auto const check = uc_log::printer::tryReadWord(jlink, *address + 4);
        if(!value || !check) { return std::nullopt; }
        bool const restarted = *check == (~*value ^ uc_log::Detail::restartMark);
        if(*check != ~*value && !restarted) {
            return std::nullopt;
        }   // being written, or junk the next boot restarts
        // the reset noted since the last read is this count's cause if it is the one that restarted; either way it is
        // spent
        auto const cause = std::exchange(resetCause_, std::nullopt);
        if(restarted && lostCountSaid_ != *value) {
            // the boot found the count not kept (the target's RAM was lost: on the RP2350 a watchdog reboot, a reset
            // by the probe, a download by another tool) and started it again: no number across it, said once per
            // value; this count is the new baseline
            lostCountSaid_ = value;
            ledger_.restart();
            before_.reset();
            sayRestarted(cause ? fmt::format("the target's RAM was not kept: {}", *cause)
                               : std::string{ramNotKept});
        }
        return Logged{.address = *address,
                      .count   = static_cast<Count>(*value >> 16U),
                      .mark    = static_cast<Ledger::Mark>(*value & 0xFFFFU)};
    }

    // Boots nobody read: said as a status error and handed to ReaderSink::unreadBoots (the printer writes it into the
    // log as a row too); a delta that cannot be counted from is said with no number.
    void sayUnread(Ledger::Verdict const& verdict) {
        if(auto const* u = std::get_if<Ledger::Uncountable>(&verdict)) {
            messages_.error(
              fmt::format("the count of boots that logged moved from {} to {}: boots may have "
                          "passed unread, how many is unknown (a power-on, a download over RAM, or "
                          "an image of another layout)",
                          u->from,
                          u->to));
            return;
        }
        auto const* unread = std::get_if<Ledger::Unread>(&verdict);
        if(unread == nullptr) { return; }
        messages_.error(
          fmt::format("{} boot{} passed unread (boots that logged {} -> {}): {} log nobody read{}",
                      unread->boots,
                      unread->boots == 1 ? "" : "s",
                      unread->from,
                      unread->to,
                      unread->boots == 1 ? "its" : "their",
                      unread->replacing ? ", the last one replaced now by the printer" : ""));
        if(unreadBoots_) { unreadBoots_(unread->boots, unread->from, unread->to); }
    }

    MessageLog&                                                      messages_;
    std::function<std::optional<std::uint32_t>()>                    address_;
    std::function<void(std::uint32_t, std::uint32_t, std::uint32_t)> unreadBoots_;
    std::function<void(std::string_view)>                            restarted_;
    Ledger                                                           ledger_;
    std::optional<std::uint32_t> lostCountSaid_;   // the junk count word said
    std::optional<std::string>   resetCause_;      // resetBy, restartAfterDownload
    std::optional<StartWords>    startWords_;      // the session's (sessionStart)
    std::optional<ReadBoot> before_;     // goesOnBehind, until the first boot is read or a download
    std::optional<Count>    replaced_;   // the count in front of the printer's own flash or reset
};

}   // namespace uc_log::printer::reader
