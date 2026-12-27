#pragma once

#include "remote_fmt/parser.hpp"
#include "remote_fmt/wire.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/Unfinished.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fmt/format.h>
#include <functional>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace uc_log { namespace printer {

    // receive buffer and frame extraction for one RTT up channel. Decoupled from the
    // transport: the caller appends raw bytes, so the framing/resync logic is testable
    // without hardware.
    struct RttChannel {
        using Clock = uc_log::printer::Clock;

        // a corrupted stream must resync in bulk (not one byte per timeout) and the buffer
        // must never grow without bound when the end marker never arrives
        static constexpr std::size_t maxBufferSize = 1024 * 1024;
        static constexpr auto        frameTimeout  = std::chrono::milliseconds{100};
        /// How long "more of this ring is on its way" (RttSource::moreToCome) holds the timeout back, from the
        /// frame's first bytes. A transport that cuts a ring's bytes into blocks brings a cut record's rest with the
        /// ring's next blocks - a few passes of its reader, or the first pass of a session that reads on (1.4 s seen
        /// on a slow probe image). A frame not whole after this time gets no rest: bytes that only look like a
        /// frame's start, or a rest that cannot come because this reader holds the probe's stream itself (it
        /// acknowledges nothing behind an unfinished record, and a full stream stops the pump). Held for good, the
        /// second was a log that stood still until the printer was restarted.
        static constexpr auto moreTimeout = std::chrono::milliseconds{5000};

        std::vector<std::byte> buffer;
        Clock::time_point      lastValidRead{Clock::now()};
        // what the image's catalog says about its frames (remote_fmt::FrameCheck): set at each session start
        remote_fmt::FrameCheck frameCheck{remote_fmt::FrameCheck::either};
        /// The bytes left out where the target cut its last records at a full ring (cutsAtFullRing), once that place is
        /// behind the channel - or the session ends: told here, not as damage.
        std::function<void(std::size_t)> onCut{};

        /// The most the target writes of a record at once (remote_fmt's staging bytes, REMOTE_FMT_STAGING_BYTES), but for
        /// one long string argument: a ring with less room than that is full.
        static constexpr std::uint32_t pieceBytes{32};
        /// How far in front of a full ring's end a record begins that is cut there - its pieces that still fitted, and the
        /// piece that did not -, and how far behind it the rest of one reaches whose pieces fit again once the ring is
        /// read. A longer record is said as damage.
        static constexpr std::size_t cutReach{256};

        /// The ring (of `size` bytes) was full as this channel began, the next byte appended being its oldest, and the
        /// target puts each piece of a record in whole or not at all with no look at the record's others
        /// (LossPolicy::Silent): a record loses its tail there, the next one its head, until not even the shortest piece
        /// fits. Bytes that are no record and begin in the last cutReach bytes of the full ring, or right behind such
        /// ones, are the target's doing, up to cutReach behind the full ring's end; any others are damage. The first
        /// whole record that ends behind that end closes the place: the ring had room, nothing more is cut there.
        void cutsAtFullRing(std::uint32_t size) { cutEnd_ = appended_ + size - 1U; }

        // A frame's age (the timeout below) counts from the arrival of its first bytes: bytes into an empty buffer
        // begin one. (Counted from the channel's last decode or last empty drain, a frame whose head came in the
        // first read behind a pause of the reader was stuck on arrival, and its tail removed as garbage one read
        // later.)
        void append(std::span<std::byte const> data) {
            if(buffer.empty() && !data.empty()) { lastValidRead = Clock::now(); }
            if(cutEnd_ && !data.empty()) { appendedAt_ = Clock::now(); }
            buffer.insert(buffer.end(), data.begin(), data.end());
            appended_ += data.size();
        }

        /// Bytes of this channel that came behind those in the buffer are lost: the unfinished frame there gets no rest
        /// and goes, and what is appended next may begin anywhere in a frame - a byte there that looks like a frame's
        /// start can ask for any number of bytes to come. So the next drains look for the first whole frame, wherever
        /// it begins, and decode from there (said with the bytes in front of it).
        void behindHole() {
            droppedAtHole_ += buffer.size();
            buffer.clear();
            behindHole_ = true;
            endCut();   // the full ring's end is no longer where it was counted to be
        }

        /// What this channel holds of records that are not whole, for the one that goes on behind it (resume()).
        [[nodiscard]] Unfinished unfinished() const {
            return {.bytes      = buffer,
                    .behindHole = behindHole_ ? std::optional{droppedAtHole_} : std::nullopt};
        }

        /// Goes on where another channel of this ring stopped: before anything is appended here.
        void resume(Unfinished const& from) {
            if(from.behindHole) {
                behindHole();
                droppedAtHole_ += *from.behindHole;
            }
            append(from.bytes);
        }

        /// No more bytes of the full ring come through this channel: what the target cut there is told.
        void endCut() {
            cutEnd_.reset();
            auto const cut = std::exchange(cutBytes_, 0);
            if(cut != 0 && onCut) { onCut(cut); }
        }

        // drain all complete frames, one printF(channel, message, catalog id) call per decoded
        // message; errorMessagef is (text) or (text, remote_fmt::ParseError), the kind telling a line lost to its
        // format from a damaged stream. haltedRecently gates the timeout-based resync (a halted target legitimately
        // pauses mid-frame); moreToCome (the transport says more of this ring is on its way, RttSource::moreToCome)
        // makes the timeout moreTimeout; the size cap is gated by neither. `ended`: the last read of a session - what
        // is unfinished then was cut by the session's end, whatever its age, and stays for the caller to say or to
        // keep, unless a whole frame stands behind it. Never cut short: what was read from the target is decoded
        // whole. Returns true when at least one message was decoded.
        template<typename PrintF,
                 typename ErrorMessageF>
        bool drain(PrintF&&                               printF,
                   std::size_t                            channelId,
                   std::unordered_map<std::uint16_t,
                                      std::string> const& stringConstantsMap,
                   ErrorMessageF&&                        errorMessagef,
                   bool                                   haltedRecently,
                   bool                                   moreToCome,
                   bool                                   ended) {
            if(buffer.empty()) {
                lastValidRead = Clock::now();
                tellCutBehind(haltedRecently, moreToCome, ended);
                return false;
            }
            if(behindHole_) { findFrame(channelId, stringConstantsMap, errorMessagef); }

            bool        gotMessage{};
            std::size_t unparsedTotal{};
            auto const  decode = [&] {
                std::span<std::byte const> remaining{buffer};
                while(true) {
                    if(cutEnd_ && cutHere(positionOf(remaining.size()), *cutEnd_)) {
                        if(!decodeAtCut(remaining,
                                        *cutEnd_,
                                        unparsedTotal,
                                        printF,
                                        channelId,
                                        stringConstantsMap,
                                        errorMessagef))
                        {
                            break;
                        }
                        gotMessage = true;
                        continue;
                    }
                    auto const parsed = remote_fmt::parseMessage(remaining,
                                                                 stringConstantsMap,
                                                                 errorMessagef,
                                                                 frameCheck);
                    remaining         = parsed.remaining;
                    unparsedTotal += parsed.discarded;
                    if(parsed.message) {
                        lastValidRead = Clock::now();
                        gotMessage    = true;
                        printF(channelId, *parsed.message, parsed.catalogId);
                        closeCutBehind(remaining);
                        continue;
                    }
                    break;
                }
                // single compaction per pass instead of one front-erase per message
                buffer.erase(buffer.begin(),
                             std::next(buffer.begin(),
                                       static_cast<std::make_signed_t<std::size_t>>(
                                         buffer.size() - remaining.size())));
            };
            decode();

            if(!buffer.empty()) {
                bool const oversized = buffer.size() > maxBufferSize;
                bool const timedOut
                  = !haltedRecently
                 && Clock::now() > lastValidRead + (moreToCome ? moreTimeout : frameTimeout);
                if(oversized
                   || (timedOut && (!ended || wholeFrame(1, stringConstantsMap).has_value())))
                {
                    // The head has been stuck for a whole timeout: what lies behind it arrived in
                    // the same stall, so a head that is not the buffer's last frame start is stuck
                    // too - resync through all of them now, not one per timeout (a target that
                    // restarts without a reset while the DLL reads can hand over a ring's worth of
                    // stale bytes: one frame per timeout took minutes for those). The last frame
                    // start may still be arriving; it gets its own timeout.
                    std::size_t dropped{};
                    std::size_t frames{};
                    auto const  age = std::chrono::duration_cast<std::chrono::milliseconds>(
                      Clock::now() - lastValidRead);
                    do {
                        auto const at = positionOf(buffer.size());
                        auto const cutEnd
                          = cutEnd_ && cutHere(at, *cutEnd_) ? cutEnd_ : std::nullopt;
                        auto const head    = dropHeadFrame();
                        auto const damaged = cutEnd ? leaveOut(at, head, *cutEnd) : head;
                        dropped += damaged;
                        frames += damaged != 0 ? 1U : 0U;
                        decode();
                    } while(hasLaterFrameStart());
                    lastValidRead = Clock::now();
                    if(frames != 0) {
                        remote_fmt::sayParseError(
                          errorMessagef,
                          fmt::format(
                            "channel {} resync: dropped {} byte{} of {} stuck frame{} ({})",
                            channelId,
                            dropped,
                            dropped == 1 ? "" : "s",
                            frames,
                            frames == 1 ? "" : "s",
                            oversized && !timedOut
                              ? std::string{"the buffer is full"}
                              : fmt::format("nothing of the frame for {} ms{}",
                                            age.count(),
                                            moreToCome ? " although more of its ring was to come"
                                                       : "")),
                          remote_fmt::ParseError::stream);
                    }
                }
            }
            tellCutBehind(haltedRecently, moreToCome, ended);
            if(unparsedTotal != 0) {
                remote_fmt::sayParseError(errorMessagef,
                                          fmt::format("channel {} corrupted data removed {} byte{}",
                                                      channelId,
                                                      unparsedTotal,
                                                      unparsedTotal == 1 ? "" : "s"),
                                          remote_fmt::ParseError::stream);
            }
            return gotMessage;
        }

    private:
        // how many bytes of the channel are in front of the last `rest` of the buffer
        [[nodiscard]] std::size_t positionOf(std::size_t rest) const {
            return appended_ - std::min(rest, appended_);
        }

        // Whether bytes that are no record and begin at `position` are what a full ring cut (cutsAtFullRing): in the reach
        // in front of its end `cutEnd`, or in the one behind it right after others it cut (a tail read in pieces).
        [[nodiscard]] bool cutHere(std::size_t position,
                                   std::size_t cutEnd) const {
            return position + cutReach > cutEnd
                && (position <= cutEnd || (position == cutTo_ && position < cutEnd + cutReach));
        }

        // Bytes that are no record from a `position` that is cutHere(). Returns how many of them are out of the cut's
        // reach: damage - and the place is behind the channel.
        std::size_t leaveOut(std::size_t position,
                             std::size_t bytes,
                             std::size_t cutEnd) {
            auto const cut = std::min(bytes, cutEnd + cutReach - position);
            cutBytes_ += cut;
            cutTo_ = position + cut;
            if(cut != bytes) { cutEnd_.reset(); }
            return bytes - cut;
        }

        // Behind a whole record, `rest` what follows it: one that ended behind the full ring's end found room there.
        void closeCutBehind(std::span<std::byte const> rest) {
            if(cutEnd_ && positionOf(rest.size()) > *cutEnd_) { cutEnd_.reset(); }
        }

        // What was cut is told once its place is behind the channel - also by time: the full ring is read to its end, and
        // nothing came behind it for moreTimeout from a target that runs -, or at the session's end.
        void tellCutBehind(bool haltedRecently,
                           bool moreToCome,
                           bool ended) {
            bool const quiet = cutEnd_ && !haltedRecently && !moreToCome
                            && appended_ + pieceBytes > *cutEnd_
                            && Clock::now() > appendedAt_ + moreTimeout;
            if(ended || quiet || !cutEnd_) { endCut(); }
        }

        // One step of the decoding at a place where a full ring's cut is no damage: what is no record there is left out,
        // what the parser says of a whole record's format is passed on, and what is out of the cut's reach is added to
        // `damaged`. False: no whole record is left in `remaining`.
        template<typename PrintF,
                 typename ErrorMessageF>
        bool decodeAtCut(std::span<std::byte const>&            remaining,
                         std::size_t                            cutEnd,
                         std::size_t&                           damaged,
                         PrintF&                                printF,
                         std::size_t                            channelId,
                         std::unordered_map<std::uint16_t,
                                            std::string> const& stringConstantsMap,
                         ErrorMessageF&                         errorMessagef) {
            auto const from   = positionOf(remaining.size());
            auto const parsed = remote_fmt::parseMessage(
              remaining,
              stringConstantsMap,
              [&errorMessagef](std::string const& text, remote_fmt::ParseError kind) {
                  if(kind == remote_fmt::ParseError::format) {
                      remote_fmt::sayParseError(errorMessagef, text, kind);
                  }
              },
              frameCheck);
            remaining = parsed.remaining;
            if(parsed.discarded != 0) { damaged += leaveOut(from, parsed.discarded, cutEnd); }
            if(!parsed.message) { return false; }
            lastValidRead = Clock::now();
            printF(channelId, *parsed.message, parsed.catalogId);
            closeCutBehind(remaining);
            return true;
        }

        // Where the first whole frame in the buffer begins, at `at` or behind it.
        [[nodiscard]] std::optional<std::size_t>
        wholeFrame(std::size_t                            at,
                   std::unordered_map<std::uint16_t,
                                      std::string> const& stringConstantsMap) const {
            std::span<std::byte const> const whole{buffer};
            while(at < whole.size()) {
                auto const parsed = remote_fmt::parseMessage(
                  whole.subspan(at),
                  stringConstantsMap,
                  [](std::string_view) {},
                  frameCheck);
                if(parsed.message) { return at + parsed.discarded; }
                // it ends at a start whose frame is not whole: the next one behind it
                at = whole.size() - parsed.remaining.size() + 1;
            }
            return std::nullopt;
        }

        // behindHole(): decoding goes on at the first whole frame in the buffer, everything in front of it dropped. None
        // yet: the buffer stays from its first frame start on (which has the timeouts of any).
        template<typename ErrorMessageF>
        void findFrame(std::size_t                            channelId,
                       std::unordered_map<std::uint16_t,
                                          std::string> const& stringConstantsMap,
                       ErrorMessageF&                         errorMessagef) {
            auto const found  = wholeFrame(0, stringConstantsMap);
            auto const begins = found ? buffer.begin() + static_cast<std::ptrdiff_t>(*found)
                                      : std::ranges::find_if(buffer, [this](std::byte b) {
                                            return remote_fmt::isFrameStart(b, frameCheck);
                                        });
            droppedAtHole_ += static_cast<std::size_t>(std::distance(buffer.begin(), begins));
            buffer.erase(buffer.begin(), begins);
            if(!found) { return; }
            behindHole_        = false;
            auto const dropped = std::exchange(droppedAtHole_, 0);
            if(dropped == 0) { return; }
            remote_fmt::sayParseError(
              errorMessagef,
              fmt::format(
                "channel {} resync: dropped {} byte{} of lines cut by a hole in the stream",
                channelId,
                dropped,
                dropped == 1 ? "" : "s"),
              remote_fmt::ParseError::stream);
        }

        // the frame at the head is stuck (incomplete or corrupt): drop it up to the next
        // start marker in one step; returns the bytes dropped
        std::size_t dropHeadFrame() {
            auto const next
              = std::find_if(std::next(buffer.begin()), buffer.end(), [this](std::byte b) {
                    return remote_fmt::isFrameStart(b, frameCheck);
                });
            auto const dropped = static_cast<std::size_t>(std::distance(buffer.begin(), next));
            buffer.erase(buffer.begin(), next);
            return dropped;
        }

        // a start marker behind the head's
        [[nodiscard]] bool hasLaterFrameStart() const {
            return buffer.size() > 1
                && std::find_if(std::next(buffer.begin()), buffer.end(), [this](std::byte b) {
                       return remote_fmt::isFrameStart(b, frameCheck);
                   }) != buffer.end();
        }

        bool        behindHole_{};      // no whole frame found since
        std::size_t droppedAtHole_{};   // of the frame the hole cut, not said yet
        std::size_t appended_{};        // every byte appended
        // cutsAtFullRing(): the first of them behind the full ring's end; none: a run that is no record is damage
        std::optional<std::size_t> cutEnd_;
        std::size_t                cutTo_{};        // the bytes left out last end there
        std::size_t                cutBytes_{};     // left out, not told yet
        Clock::time_point          appendedAt_{};   // the last bytes, while there is a cutEnd_
    };

}}   // namespace uc_log::printer
