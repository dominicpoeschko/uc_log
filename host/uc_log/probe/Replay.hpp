#pragma once
// The log a killed printer had received and not written (PlaceKeeper.hpp, Journal.hpp), written by the next one before
// it goes to the probe: the journal's blocks behind the place, decoded with the catalog of the image they came from, the
// lines left out that are in the killed printer's log file already. What the probe holds behind the last block comes
// the ordinary way afterwards, with the unfinished heads of records the journal ends in.
//
// The blocks are taken as ProbeRtt takes them from the stream: a ring's bytes by their offset, a boot or a session's
// beginning by its epoch. Two boots' lines do not meet in the merge by target time: the old boot's are written first.
// A boot that is not known to be of the place's image ends it (sameImage): its strings and its rings are another's, the
// source takes that boot's blocks and those behind it from the keeper (PlaceKeeper::takeRest). Where the journal has
// a hole, a boot's beginning can have gone with it, and with it the only word of its image: the bytes of a boot that is
// not the place's are left out then and said (leftOut()), until a boot whose beginning is there.
#include "remote_fmt/parser.hpp"
#include "uc_log/detail/Lifetimebound.hpp"
#include "uc_log/printer/KilledLog.hpp"
#include "uc_log/printer/RttChannel.hpp"
#include "uc_log/printer/WrittenLog.hpp"
#include "uc_log/probe/HostWire.hpp"
#include "uc_log/probe/Journal.hpp"
#include "uc_log/probe/PlaceKeeper.hpp"
#include "uc_log/probe/Session.hpp"
#include "uc_log/probe/Wire.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <fmt/format.h>
#include <iterator>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace uc_log::probe {

class Replay {
public:
    using W = HostWire;

    struct Counts {
        std::uint64_t lines{};     // given to the log
        std::uint64_t written{};   // left out: in the killed printer's log file
        std::uint64_t bytes{};     // of the stream, missing between two blocks
        bool          operator==(Counts const&) const = default;
    };

    /// From `place` on; `written`: by log channel, the first lines behind it that are not given to the log. `strings`:
    /// nullopt, no line is decoded - the place still moves over the blocks.
    Replay(KeptPlace                                  place,
           uc_log::printer::LineCounts                written,
           std::optional<uc_log::printer::LogStrings> strings,
           uc_log::printer::KilledLog const& log      UC_LOG_LIFETIMEBOUND)
      : place_{std::move(place)}
      , written_{std::move(written)}
      , strings_{std::move(strings)}
      , log_{log}
      , fits_{place_.stringsFit()} {
        place_.carry.resize(std::max(place_.carry.size(), place_.handed.size()));
        for(std::size_t ring = 0; ring != place_.carry.size(); ++ring) {
            if(isLog(ring)) { decoder(ring).resume(place_.carry[ring]); }
        }
    }

    enum class Taken : std::uint8_t {
        yes,
        unreadable,   // its frame is none of the protocol's
        otherBoot     // a boot begins that is not known to be of the place's image
    };

    /// The next block; nothing of it counts unless it was taken.
    Taken take(JournalBlock const& from) {
        W::Block   block{};
        auto const taken = Frame::take(std::span{from.frame}, block);
        if(!taken || *taken != from.frame.size()) { return Taken::unreadable; }
        if(auto const* const session = std::get_if<W::RttSession>(&block.body);
           session != nullptr && !sameBoot(*session)
           && (!fits_
               || sameImage(place_.image, BootImage::of(session->boots, session->epoch)) != true))
        {
            return Taken::otherBoot;
        }
        if(place_.next && from.position > *place_.next) {
            // the killed printer could not keep what stood between (Journal.hpp): as behind any loss, the rings' offsets
            // go on from here. Whether a boot was among it, the next ring bytes say (their session's epoch).
            holes_.push_back(Hole{.bytes = from.position - *place_.next, .end = from.position});
            counts_.bytes += holes_.back().bytes;
            unknownOffset_.assign(place_.handed.size(), char{1});
            place_.between = true;
        }
        bool const news = !place_.said || from.position > *place_.said;
        if(auto const* const data = std::get_if<W::RttData>(&block.body);
           data != nullptr && ofAnUnknownBoot(*data))
        {
            leftOut_.push_back(
              LeftOut{.at = from.position, .end = from.next(), .bytes = data->data.size()});
        }
        std::visit([&](auto const& body) { took(body, news); }, block.body);
        place_.had  = from.position;
        place_.next = from.next();
        if(news) { place_.said = from.position; }
        return Taken::yes;
    }

    /// Where the stream stands behind the blocks taken, with the records they leave unfinished.
    [[nodiscard]] KeptPlace place() const {
        auto out = place_;
        out.carry.assign(out.carry.size(), {});
        for(auto const& [ring, channel] : decoders_) { out.carry[ring] = channel.unfinished(); }
        return out;
    }

    [[nodiscard]] Counts const& counts() const UC_LOG_LIFETIMEBOUND { return counts_; }

    /// Bytes of the stream the journal does not have, in front of the block at `end`.
    struct Hole {
        std::uint64_t bytes{};
        std::uint64_t end{};
    };

    [[nodiscard]] std::span<Hole const> holes() const UC_LOG_LIFETIMEBOUND { return holes_; }

    /// A block of a boot whose beginning went with a hole: `bytes` of the log that nothing is decoded of.
    struct LeftOut {
        std::uint64_t at{};
        std::uint64_t end{};
        std::uint64_t bytes{};
    };

    [[nodiscard]] std::span<LeftOut const> leftOut() const UC_LOG_LIFETIMEBOUND { return leftOut_; }

private:
    // A boot's beginning comes in front of its bytes, unless it went with a hole - also one nobody can see, in front of
    // the first block a place ever had. Without it only the place's own boot is known.
    [[nodiscard]] bool ofAnUnknownBoot(W::RttData const& data) const {
        return place_.fenced ? data.epoch != place_.epoch : place_.between;
    }

    [[nodiscard]] bool isLog(std::size_t ring) const {
        return std::ranges::contains(place_.logRings, static_cast<std::uint32_t>(ring));
    }

    [[nodiscard]] bool sameBoot(W::RttSession const& session) const {
        return place_.fenced && session.fenced && session.epoch == place_.epoch;
    }

    uc_log::printer::RttChannel& decoder(std::size_t ring) UC_LOG_LIFETIMEBOUND {
        auto& channel = decoders_[ring];
        if(strings_) { channel.frameCheck = strings_->frameCheck; }
        return channel;
    }

    void took(W::RttData const& data,
              bool /*news*/) {
        if(data.ring >= place_.handed.size()) { return; }
        auto&      handed = place_.handed[data.ring];
        auto const size   = static_cast<std::uint32_t>(data.data.size());
        if(ofAnUnknownBoot(data)) {
            // no head of a record goes on (the source begins it where the running image is that boot's)
            decoders_.clear();
            place_.between = true;
            if(data.ring < place_.more.size()) { place_.more[data.ring] = data.more ? 1U : 0U; }
            handed = data.offset + size;
            return;
        }
        place_.between = false;   // (behind a hole: the boot the place stood in goes on)
        if(data.ring < unknownOffset_.size() && std::exchange(unknownOffset_[data.ring], char{})) {
            if(isLog(data.ring) && data.offset != handed) { decoder(data.ring).behindHole(); }
            handed = data.offset;
        }
        if(data.ring < place_.more.size()) { place_.more[data.ring] = data.more ? 1U : 0U; }
        // (as ProbeRtt: modulo 2^32, bytes the place has already are left out)
        auto const ahead = static_cast<std::int32_t>(data.offset - handed);
        auto const have  = ahead > 0 ? 0U : std::min(size, static_cast<std::uint32_t>(-ahead));
        if(have == size) { return; }
        handed = data.offset + size;
        if(!isLog(data.ring)) { return; }
        auto& channel = decoder(data.ring);
        if(!strings_) {
            // nothing of it is decoded: what comes next may begin anywhere in a record
            channel.behindHole();
            return;
        }
        auto const& catalog = *strings_;
        channel.append(std::span{data.data}.subspan(have));
        // nothing here is stuck: what is not whole yet goes on in the next block, or with the probe
        channel.drain([this](std::size_t                           from,
                             std::string_view                      message,
                             std::optional<remote_fmt::catalog_id> id) { line(from, message, id); },
                      data.ring,
                      catalog.strings,
                      log_.wrong,
                      true,
                      true,
                      false);
    }

    // A line of the boot the place stands in. The boots unread before it are told above its first line: the killed
    // printer's log has them where it has that line.
    void noteRead(bool isInTheLog) {
        if(!place_.boots) { return; }
        auto const now = ReadBoot::of(place_.epoch, place_.boots->logged, place_.boots->check);
        if(!isInTheLog && place_.read && place_.read->epoch != now.epoch && log_.bootRead) {
            log_.bootRead(*place_.read,
                          place_.epoch,
                          {.logged = place_.boots->logged, .check = place_.boots->check});
        }
        place_.read = now;
    }

    void line(std::size_t                           channel,
              std::string_view                      message,
              std::optional<remote_fmt::catalog_id> id) {
        auto const left       = written_.find(channel);
        bool const isInTheLog = left != written_.end() && left->second != 0;
        noteRead(isInTheLog);
        if(isInTheLog) {
            --left->second;
            ++counts_.written;
            return;
        }
        ++counts_.lines;
        log_.entry(channel, message, id);
    }

    void took(W::RttSession const& session,
              bool /*news*/) {
        bool const goesOn = sameBoot(session);
        if(!goesOn) {
            decoders_.clear();
            // the target's times start again
            static_cast<void>(log_.writeAll());
        }
        if(!goesOn || place_.between) { std::ranges::fill(place_.more, std::uint8_t{}); }
        place_.session = session.number;
        place_.epoch   = session.epoch;
        place_.fenced  = session.fenced;
        place_.boots   = session.boots;
        place_.between = false;
        unknownOffset_.clear();
        std::ranges::fill(place_.handed, 0U);
    }

    void took(W::RttEvent const& event,
              bool               news) {
        if(event.what == RttChange::reinit || event.what == RttChange::offsetsOutOfRange) {
            place_.between = true;
            std::ranges::fill(place_.more, std::uint8_t{});
        } else if(event.what == RttChange::lost && news) {
            log_.sayError(
              fmt::format("⚠ {} byte{} of the log lost at the probe: a memory access failed behind "
                          "the read offset that covers them",
                          event.bytes,
                          event.bytes == 1 ? "" : "s"));
        }
    }

    // (a read offset that landed in a new boot's block, and what has no place in the pump's stream)
    template<typename Other>
    void took(Other const&,
              bool) {}

    KeptPlace                                  place_;
    uc_log::printer::LineCounts                written_;
    std::optional<uc_log::printer::LogStrings> strings_;
    uc_log::printer::KilledLog const&          log_;
    bool fits_;   // the strings, to the boot the place stood in
    std::map<std::size_t, uc_log::printer::RttChannel> decoders_{};   // by up ring
    std::vector<char>                                  unknownOffset_{};
    std::vector<Hole>                                  holes_{};
    std::vector<LeftOut>                               leftOut_{};
    Counts                                             counts_{};
};

/// The log the killed printer before this one left in `keeper`'s directory, into `log`; nothing where there is none.
inline void replayKilled(PlaceKeeper&                      keeper,
                         uc_log::printer::KilledLog const& log) {
    auto killed = keeper.recover(log.writeAll());
    if(!killed) { return; }
    std::uint64_t bytes{};
    for(auto const& block : killed->blocks) { bytes += block.frame.size(); }
    auto strings = killed->strings && killed->place.stringsFit() ? log.strings(*killed->strings)
                                                                 : std::nullopt;
    if(!strings) {
        log.sayError(fmt::format(
          "⚠ the printer before this one was killed with {} bytes of the probe's stream not "
          "written: "
          "they are another image's than this printer can decode (its string catalog is not "
          "beside the place) and are left out",
          bytes));
    }
    bool const decodes = strings.has_value();
    Replay replay{std::move(killed->place), std::move(killed->written), std::move(strings), log};
    std::vector<JournalBlock> rest;
    for(auto block = killed->blocks.begin(); block != killed->blocks.end(); ++block) {
        auto const taken = replay.take(*block);
        if(taken == Replay::Taken::otherBoot) {
            rest.assign(std::make_move_iterator(block),
                        std::make_move_iterator(killed->blocks.end()));
            break;
        }
        if(taken == Replay::Taken::unreadable) {
            log.sayError(
              fmt::format("⚠ the block at {} of the journal a killed printer left is none "
                          "of this printer's protocol: it is left out with what stands "
                          "behind it",
                          block->position));
            break;
        }
    }
    static_cast<void>(log.writeAll());
    auto const& counts = replay.counts();
    // (a printer killed before its place moved found the same hole: said once)
    std::uint64_t missing{};
    for(auto const& hole : replay.holes()) {
        missing += keeper.unsaid(hole.end - hole.bytes, hole.end);
    }
    if(missing != 0) {
        log.sayError(
          fmt::format("⚠ the printer before this one ended without writing {} bytes of "
                      "the probe's stream it had received (it was killed, and its journal "
                      "does not have them): that part of the log is lost",
                      missing));
    }
    std::uint64_t leftOut{};
    for(auto const& block : replay.leftOut()) {
        if(keeper.unsaid(block.at, block.end) != 0) { leftOut += block.bytes; }
    }
    if(leftOut != 0) {
        log.sayError(fmt::format(
          "⚠ {} bytes of the log are of a boot whose beginning is missing (it went with "
          "the printer before this one): which image's strings they need is not known, "
          "they are left out",
          leftOut));
    }
    auto place = replay.place();
    // (said up to here)
    if(!replay.holes().empty()) { place.hole = replay.holes().back().end; }
    if(!replay.leftOut().empty()) {
        place.hole = std::max(place.hole.value_or(0), replay.leftOut().back().end);
    }
    if(missing != 0 || leftOut != 0) {
        static_cast<void>(log.writeAll());
        if(place.hole) { keeper.saidHole(*place.hole); }
    }
    keeper.replayed(std::move(place), std::move(rest));
    if(decodes) {
        log.say(fmt::format(
          "the printer before this one was killed: {} line{} it had received and not written are "
          "in this log now ({} bytes of its journal; {} line{} of them stood in its log file{})",
          counts.lines,
          counts.lines == 1 ? "" : "s",
          bytes,
          counts.written,
          counts.written == 1 ? "" : "s",
          killed->cut == 0
            ? std::string{}
            : fmt::format(", a row cut short after {} bytes taken out of it", killed->cut)));
    }
}

}   // namespace uc_log::probe
