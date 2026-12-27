#pragma once
// RTT read by a Kvasir debug probe itself, as the reader's RttSource: the probe's pump reads the target's rings where
// the wires are and tells their bytes on this client's stream channel (uc_log/probe/Wire.hpp: RttOpen, RttData,
// RttEvent, RttSession). A pass here takes what the stream has brought and hands it out ring by ring.
//
// The fence against a boot, the read offsets, what is lost when: the pump's - on the probe the algorithm the printer's
// own reader has (uc_log/host_rtt/Rings.hpp). This client asks for every byte: while the printer is slower than the
// target logs, the stream fills, the pump stops moving the read offsets, and the target counts what it cannot log, as
// with any reader.
//
// A source lives on one connection, and the reader makes a new connection for every session. What carries the log
// across them is the client's place in the probe's stream (PumpResume, kept by the reader): the probe keeps what the
// client has not acknowledged, and a source acknowledges every block of the pump AS IT TAKES IT from the stream - on
// receipt, not once its lines are in the log file (a printer whose log file is written late held the probe's stream
// ring, and with it the pump; a small ring lost records); batched, every acknowledgeEvery. What a source took and had
// not done with when it ends goes to the next one in memory (PumpResume::carried), and the next source names the
// last block it received - the probe hands out what stands behind it. So a connection that dies, or ends for a new
// session, loses nothing and brings nothing twice: bytes that come again are known by their place in their ring
// (RttData::offset) and left out.
//
// With a PlaceKeeper (uc_log/probe/PlaceKeeper.hpp; the reader engages one, PumpResume::keepIn) the place as far as the
// log file has it is kept in a file beside it, with the bytes of a record the decoder holds unfinished: the next
// printer started there goes on from the file. A printer that ended (stop, signal) has written all it received; one
// that was killed left what it had received and not written in its journal: a block is in there before the probe is
// told of it and before a byte of it is handed out, and the next printer writes those lines before it comes here
// (Replay.hpp). Where the journal could not take them, the next one finds the stream's first block behind the place's
// `next` and says how much went with it.
//
// A probe that started again has nothing of what it held for this printer: the place, what it had read and not
// delivered. The printer sees it by the probe's run (Welcome::run) and says it once; the log goes on from where the
// probe's new pump begins.
//
// The stream channel is one, and this source is its reader: the blocks of a profile the probe runs for this client
// come between the log's and are handed to the sum that adds them up (profileInto).
#include "uc_log/detail/Lifetimebound.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/RttSource.hpp"
#include "uc_log/printer/Unfinished.hpp"
#include "uc_log/probe/Client.hpp"
#include "uc_log/probe/PlaceKeeper.hpp"
#include "uc_log/probe/ProfileSum.hpp"
#include "uc_log/probe/StatusText.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <filesystem>
#include <fmt/format.h>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace uc_log::probe {

/// What a printer keeps from one connection to the next about its place in a probe's RTT stream.
struct PumpResume {
    std::uint64_t
      token{};   // the place's name (RttOpened::token); 0: there is none to come back to
    std::uint32_t block{};   // the control block it reads
    /// The last block of the pump that is done with - its bytes handed to the reader, its news taken - and with it
    /// every block in front of it (Block::position); nullopt: none yet.
    std::optional<std::uint64_t> had{};
    /// The last block whose message was said: what comes again is not said again.
    std::optional<std::uint64_t> said{};
    std::uint32_t                session{};   // the pump's session the offsets below count in
    std::uint32_t                epoch{};     // the RTT epoch of that session
    bool                         fenced{};    // false: no epoch fences it
    std::optional<BootWords>     boots{};     // the words behind the epoch as that session began
    /// The last boot whose log bytes were handed out (KeptPlace::read); it stays where the place does not.
    std::optional<ReadBoot> read{};
    /// That session is over (a boot was seen, or offsets outside a ring): what stands next in the place is the
    /// beginning of the next one.
    bool between{};
    std::vector<std::uint32_t>
      handed{};   // by up ring: the offset behind the last byte handed to the reader
    /// The source before ended at the mark of its own close: nothing of its was on the way.
    bool closed{};
    /// The source before closed for a reset the firmware announced (RttClose::resetPause): where its printer is not
    /// back by the pause's end the probe reads for the place - what it read there is the printer's to take first
    /// when it comes back to replace the boot itself (ProbeTransport::placePaused). Every source's end says it anew.
    bool paused{};
    /// The source before took the probe's ProbeRestart and handed out every block in front of it: the probe tells it
    /// behind every block it had read for this place (Wire.hpp ProbeRestart), so all it read is with the
    /// reader, and what it did not read stays in the target's rings for its next run. A restart without it (no
    /// ProbeRestart came, or blocks were left unhanded) lost what the probe had read and not delivered.
    bool restartHanded{};
    /// What the probe told of stretches in which it could not read the target, as far as it is not said yet.
    HeldNews held{};
    /// The probe the token is of: its serial and its run (Welcome).
    std::uint32_t serial{};
    std::uint32_t run{};
    /// The place was read from the file a printer before this one left.
    bool fromFile{};
    /// The printer replaced the boot itself (its reset, its flashing: ProbeTransport::bootReplaced) and has not opened
    /// RTT since: its next new place asks for the session from its beginning (RttOpen::fromBeginning).
    bool replaced{};
    /// Where the log file stands is kept track of, and the place kept in a file; none: nowhere.
    std::shared_ptr<PlaceKeeper> keeper{};
    /// The last block of the pump taken from the stream (and with it every one in front of it): the probe is told it
    /// (StreamAck) as it is taken, and keeps none of them. The next connection names it (RttResume::last).
    std::optional<std::uint64_t> received{};
    /// Where the block behind `had` begins in the stream (its position and its frame's bytes): from a file, the first
    /// block the probe hands to the next printer is that one - one behind it says that blocks went with a printer that
    /// was killed before it had written them.
    std::optional<std::uint64_t> next{};

    /// A block of the pump taken from the stream, with where the block behind it begins.
    struct Received {
        HostWire::Block block{};
        std::uint64_t   next{};
    };

    /// Blocks taken (and acknowledged) that were not done with when their source ended: the next source of the same
    /// place takes them first, in front of what the probe hands it.
    std::deque<Received> carried{};
    /// The place's catalog, rings and opening (KeptPlace): what its stream is decoded with, and by whom it is opened.
    std::optional<std::uint64_t> strings{};
    std::optional<BootImage>     image{};
    std::vector<std::uint32_t>   logRings{};
    std::uint8_t                 buffers{};
    std::uint32_t                epochAt{};
    std::uint32_t                announcedAt{};
    /// By up ring: the last block of it handed out whole said more of the ring is to come (RttData::more) - so the
    /// record a block cut waits for its tail across connections, and across printers.
    std::vector<std::uint8_t> more{};
    /// What the place's stream brings next is a boot of the image whose catalog the place names, and the source that
    /// found it decodes with another (ProbeRtt::ofAnotherImage): the next source takes it, with that catalog.
    bool placesImage{};
    /// From the file of the printer before: by up ring, what its decoder held of an unfinished record - the reader
    /// hands it to its decoder in front of the ring's first bytes (where the boot is the same: its epoch).
    std::vector<uc_log::printer::Unfinished> carry{};

    /// The probe told only what is in the log file, and the place kept in `file` (empty: in no file) with the name
    /// of its `target` (the printer's --device).
    void keepIn(std::filesystem::path file,
                std::string           target) {
        keeper = std::make_shared<PlaceKeeper>(std::move(file), std::move(target));
    }
};

template<typename Transport>
class ProbeRtt final : public uc_log::printer::RttSource<Transport> {
public:
    using Base     = uc_log::printer::RttSource<Transport>;
    using W        = HostWire;
    using Clock    = uc_log::printer::Clock;
    using MessageF = std::function<void(std::string_view)>;
    using NameRead = std::function<bool(std::uint32_t, std::span<std::byte>)>;

    /// Bytes taken from the stream and not handed out yet, above which a pass takes no more from the channel: the
    /// probe's stream then fills, and the pump holds the target back.
    static constexpr std::size_t pendingLimit{std::size_t{256} * 1024};
    /// How long a drain or a close waits for its mark on the stream.
    static constexpr std::chrono::milliseconds markTimeout{3000};
    /// How often a request the probe has no room for now is asked again, the stream's blocks taken in between.
    static constexpr int busyTries{64};

    /// The pump on the control block at `block` (the map's address) with `totalBuffers` buffers, the session fenced by
    /// the RTT epoch at `epochAddress`; `announcedAddress`: the image's announced-reset block, which the probe listens
    /// at while it reads for this printer away (Wire.hpp RttOpen). `client` has its stream channel open, and no other
    /// source reads it. nullptr:
    /// the probe found no such block. `nameRead`: how a ring's name is read (it lies in flash: the reader's gated
    /// read). `say`, `sayError`: what the stream tells that the user should read. `resume`: the printer's place in
    /// the probe's stream, kept by the caller from one connection to the next.
    static std::unique_ptr<ProbeRtt> open(Client&                      client,
                                          std::uint32_t                block,
                                          std::uint32_t                totalBuffers,
                                          std::optional<std::uint32_t> epochAddress,
                                          std::optional<std::uint32_t> announcedAddress,
                                          NameRead                     nameRead,
                                          MessageF                     say,
                                          MessageF                     sayError,
                                          PumpResume&                  resume) {
        if(totalBuffers > 2 * Limit::rttRings) { return nullptr; }
        if(resume.keeper) { takeFile(client, block, resume, sayError); }
        if(resume.token != 0 && resume.run != client.welcome().run) {
            // the token is of a run of the probe that is over
            if(resume.restartHanded) {
                say(
                  "the probe started again: it had handed everything it read of the log to this "
                  "printer before it went, the log goes on from where the target's rings stand");
            } else {
                sayError(fmt::format(
                  "⚠ the probe started again{}: what it had read of the log and this printer did "
                  "not have yet is lost, the log goes on from where the probe reads now",
                  resume.fromFile ? " since the printer before this one stopped" : ""));
            }
            resume.token = 0;
        }
        // (a place whose catalog is known is one in the stream, whatever block the image has now: the target was flashed
        // since, and the replaced image's session ends in it - begins() keeps the two apart)
        bool const asks = resume.token != 0 && (resume.block == block || resume.strings);
        auto const last = resume.received ? resume.received : resume.had;
        // (what the source before took as its connection went: named as received here, so in the journal first)
        if(resume.keeper) { resume.keeper->journal(); }
        try {
            auto opened     = client.call(W::RttOpen{
              .block     = block,
              .buffers   = static_cast<std::uint8_t>(totalBuffers),
              .epoch     = epochAddress.value_or(0),
              .announced = announcedAddress.value_or(0),
              .lossless  = true,
              .resume
              = asks ? std::optional{RttResume{.token = resume.token, .last = last}} : std::nullopt,
              .fromBeginning = resume.replaced});
            resume.replaced = false;
            return std::unique_ptr<ProbeRtt>{
              new ProbeRtt{client,
                           std::move(opened),
                           Opening{.block       = block,
                                   .buffers     = static_cast<std::uint8_t>(totalBuffers),
                                   .epochAt     = epochAddress.value_or(0),
                                   .announcedAt = announcedAddress.value_or(0)},
                           asks, std::move(nameRead),
                           std::move(say),
                           std::move(sayError),
                           resume}
            };
        } catch(Refused const& e) {
            // (the place, if one was named, is still kept: the next try names it again)
            if(e.why == Failure::noRttBlock) { return nullptr; }
            throw;
        }
    }

    ProbeRtt(ProbeRtt const&)            = delete;
    ProbeRtt& operator=(ProbeRtt const&) = delete;

    /// Blocks that are not the pump's (a profile's, events) one pass takes from the stream at most: a probe that
    /// tells them faster than they are taken apart - a profile of very many addresses - must not keep the reader in
    /// one pass, where it decodes no log and serves no request.
    static constexpr unsigned otherBlocksAPass{1024};

    /// The probe is told what the printer received (acknowledgeReceived) at most this often while a log is read pass
    /// after pass - each acknowledgement is a turn of the probe's core in front of its pump and a segment on its link;
    /// a pass every millisecond acknowledged one by one cost a busy log ~1000 of them a second - and at once once the
    /// blocks it holds unacknowledged reach acknowledgeBytes. 10 ms of the fastest log the probe reads (~0.6 MB/s) are
    /// ~6 KiB of its stream ring (64 KiB and up).
    static constexpr std::chrono::milliseconds acknowledgeEvery{10};
    static constexpr std::size_t               acknowledgeBytes{std::size_t{16} * 1024};

    /// How long a pass takes blocks from the stream at most. A read of a link that waits a moment for bytes (a USB
    /// transfer's timeout is 1 ms at least) finds some every time while the target logs: without an end of its own
    /// a pass took until pendingLimit, and handed out one chunk of a ring - the printer fell behind by all it held.
    /// As long as acknowledgeEvery: the probe hears of what was taken.
    static constexpr std::chrono::milliseconds takeTime{acknowledgeEvery};
    /// The same once what was taken fills a ring's out: the pass has its bytes, and only what came already (a
    /// connection's last blocks, the probe's ProbeRestart) is worth a look. A 4 KiB chunk a pass of this length is
    /// 2 MB/s, above what the link brings.
    static constexpr std::chrono::milliseconds takeTimeFilled{2};

    /// Where the blocks of a profile go that this source takes from the stream (it outlives the source).
    void profileInto(ProfileSum& sum) { profile_ = &sum; }

    /// Nothing is said to the probe here: the connection's end leaves the place to the next source - with the blocks
    /// this one took and did not do with (the probe was told them: they are the printer's alone now).
    ~ProbeRtt() override {
        resume_.closed        = closed_ && lastMark_ == closeMark_ && queue_.empty();
        resume_.paused        = closedForReset_;
        resume_.restartHanded = restartTold_ && handedAll();
        std::deque<PumpResume::Received> carried;
        for(auto& piece : queue_) {
            carried.push_back(
              PumpResume::Received{.block = std::move(piece.raw), .next = piece.next});
        }
        // (behind them what the source before left and this one, ended at a boot in it, did not take)
        std::ranges::move(resume_.carried, std::back_inserter(carried));
        resume_.carried = std::move(carried);
    }

    [[nodiscard]] bool ofAnotherImage() const override { return resume_.placesImage; }

    [[nodiscard]] bool keepsPlace() const override { return resume_.keeper != nullptr; }

    /// With a keeper: the place is in its file from here on, with the catalog its stream is decoded with. A place can
    /// stand boots in front of the one that runs, and the target was flashed among them: a boot of the image that runs
    /// is decoded with the catalog the source begins with, one of the place's image is left to a source that has its
    /// catalog (ofAnotherImage), and nothing is handed out of one that is neither's.
    void begins(typename Base::Beginning const& beginning) override {
        stringsRun_ = beginning.strings.has_value();
        // (blocks taken before the strings were known: the ones a place brings, nextBoot's)
        if(auto const first = std::ranges::find(queue_, true, &Piece::running);
           !stringsRun_ && first != queue_.end())
        {
            endsHere(*first);
        }
        auto const& keeper = resume_.keeper;
        if(!keeper) { return; }
        if(!beginning.strings && !resumed_) {
            // asked for the rest of the place's session with the strings the place names, and the probe kept no such
            // place: what stands here is another's, the next source's
            ended_ = true;
            return;
        }
        auto const strings = beginning.strings
                             ? std::optional{PlaceKeeper::hashOf(*beginning.strings)}
                             : resume_.strings;
        auto const whose
          = beginning.strings && resume_.strings ? whoseBoot(strings) : WhoseBoot::running;
        if(whose == WhoseBoot::places && strings != resume_.strings) {
            resume_.placesImage = true;
            ended_              = true;
            return;
        }
        foreign_ = whose == WhoseBoot::unknown;
        if(foreign_) {
            sayError_(
              "⚠ the image was replaced since this log's place, and the probe holds the log of a "
              "boot "
              "between that place and the one that runs: which image's strings it needs is not "
              "known, it is left out");
        } else {
            if(beginning.strings) {
                resume_.strings = keeper->keepStrings(*beginning.strings);
                // (another build with the very same catalog: the place's stays the one its next boots are known by)
                if(whose == WhoseBoot::running) {
                    resume_.image = BootImage::of(opened_.boots, opened_.epoch);
                }
            }
            resume_.logRings = beginning.logRings;
        }
        auto place  = placeNow();
        place.carry = beginning.unfinished;
        place.carry.resize(place.handed.size());
        keeper->begin(std::move(place), beginning.log);
    }

    [[nodiscard]] typename Base::Status started() const override { return statusNow(true); }

    std::optional<typename Base::BufferDesc> rttBufferDesc(bool          down,
                                                           std::uint32_t index) override {
        auto const& rings = down ? opened_.down : opened_.up;
        if(index >= rings.size()) { return std::nullopt; }
        auto const& ring = rings[index];
        std::string name;
        if(ring.namePointer != 0) {
            std::array<std::byte, Limit::name> raw{};
            if(!nameRead_ || !nameRead_(ring.namePointer, raw)) { return std::nullopt; }
            for(auto const b : raw) {
                if(b == std::byte{}) { break; }
                name += static_cast<char>(b);
            }
        }
        typename Base::BufferDesc d{};
        d.name   = std::move(name);
        d.index  = index;
        d.isDown = down;
        d.size   = ring.size;
        d.flags  = ring.flags;
        return d;
    }

    /// What the stream has brought, at most an out of each ring, in the stream's order: what stands behind a block
    /// that did not fit its ring's out whole waits with it, so no ring's bytes come a pass in front of what the probe
    /// read before them (a line in front by more than the merge by target time waits stayed in front in the log). A
    /// ring without an out is not the reader's: its bytes are dropped.
    std::vector<std::span<std::byte>> readPass(typename Base::Outs outs) override {
        sayKeeperTrouble();
        // (the pump's blocks end the loop by their bytes; the others bring none, so they are counted)
        auto const began = Clock::now();
        Waiting    waiting{outs};
        for(unsigned others = 0;
            others != otherBlocksAPass && !ended_ && waiting.count(queue_) < pendingLimit
            && Clock::now() - began < (waiting.fillsAnOut() ? takeTimeFilled : takeTime);)
        {
            auto block = client_.nextBlock(Clock::now());
            if(!block) { break; }
            if(!block->position) { ++others; }
            takeReceived(*block);
        }
        acknowledgeReceived(true);
        if(auto const text = resume_.held.due(Clock::now())) { sayError_(*text); }
        std::vector<std::size_t> filled(outs.size());
        for(auto& piece : queue_) {
            begun(piece);   // (everything in front of it is handed out)
            if(piece.nexts) { break; }
            auto const  rest = std::span{piece.bytes}.subspan(piece.handed);
            std::size_t n{rest.size()};   // a ring nobody reads: all of it is done with
            // (bytes on both sides of a hole are two reads')
            if(piece.hole && piece.ring < filled.size() && filled[piece.ring] != 0) { break; }
            takeHoleOf(piece);
            if(!foreign_ && piece.ring < outs.size() && !outs[piece.ring].empty()) {
                auto const out = outs[piece.ring].subspan(filled[piece.ring]);
                n              = std::min(rest.size(), out.size());
                std::copy_n(rest.begin(), n, out.begin());
                filled[piece.ring] += n;
            }
            handedOut(piece, n);
            if(piece.handed != piece.bytes.size()) { break; }
        }
        settle();
        std::vector<std::span<std::byte>> got(outs.size());
        for(std::size_t i = 0; i != outs.size(); ++i) { got[i] = outs[i].first(filled[i]); }
        return got;
    }

    /// Every ring read whole by the probe, now, and all of it handed out with what was pending (the spans are this
    /// source's until its next call).
    std::vector<std::span<std::byte>> drain(typename Base::Outs outs) override {
        sayKeeperTrouble();
        if(closed_) {
            readToMark(closeMark_);
        } else if(!ended_) {
            // While another client flashes the target the probe drains nothing (busy): it read the rings before the
            // flashing began, so what the stream holds is all there is. With no session on the probe any more
            // (badRequest) how it ended stands in the stream, and what has not come yet is handed out again to the
            // next connection. Either way: what the stream has now.
            bool takeWhatCame = othersFlash_;
            if(!takeWhatCame) {
                try {
                    bool complete{true};
                    readToMark(asked([&] {
                        auto const drained = client_.call(W::RttDrain{});
                        complete           = drained.complete;
                        return drained.mark;
                    }));
                    drainLeftSome_ = !complete;
                } catch(Refused const& e) {
                    if(e.why != Failure::badRequest && !flashedByAnother(e)) { throw; }
                    takeWhatCame = true;
                }
            }
            if(takeWhatCame) {
                while(!ended_) {
                    auto block = client_.nextBlock(Clock::now());
                    if(!block) { break; }
                    takeReceived(*block);
                }
                // what had not come - the rest of a record, the session's end - comes to the next source: its link
                // lags behind the probe's stream (where the end did come, the next source begins in another boot or
                // after a probe's restart that handed everything: a head kept is dropped there, or goes on)
                drainLeftSome_ = true;
            }
        }
        acknowledgeReceived();
        // closed for good, or for the printer's own reset: nobody may be there to say it later
        if(closed_ && !closedForReset_) {
            if(auto const text = resume_.held.rest()) { sayError_(*text); }
        }
        drained_.assign(outs.size(), {});
        for(auto& piece : queue_) {
            begun(piece);   // (everything in front of it has just been handed out)
            if(piece.nexts) { break; }
            auto const rest = std::span{piece.bytes}.subspan(piece.handed);
            // (a drain is one read: bytes in front of the hole leave it to the decoder's timeout)
            if(piece.ring < drained_.size() && drained_[piece.ring].empty()) { takeHoleOf(piece); }
            if(!foreign_ && piece.ring < outs.size() && !outs[piece.ring].empty()) {
                drained_[piece.ring].insert(drained_[piece.ring].end(), rest.begin(), rest.end());
            }
            handedOut(piece, rest.size());
        }
        settle();
        // Closed for a reset the firmware announced, and handed everything up to the close: the session the place
        // stands in ends with the reset - what comes next there is the next session's beginning (the one this
        // printer opens after the pause, or the probe for it), not a boot nobody saw.
        if(closedForReset_ && lastMark_ == closeMark_ && queue_.empty()) { resume_.between = true; }
        std::vector<std::span<std::byte>> got(outs.size());
        for(std::size_t i = 0; i != outs.size(); ++i) { got[i] = drained_[i]; }
        return got;
    }

    [[nodiscard]] bool heldByAnother(bool resetSeen) override {
        // what the stream told since, while another client flashes or its flashing failed - or behind a reset seen:
        // a flashing's flashFailed comes in front of the reset that ended it (a look at the target waits for the
        // target behind another's flashing, Transport othersHaveIt), and is taken before that reset ends the
        // session; a flashEnd or a resetEnd ends the hold (take)
        while((resetSeen || othersFlash_ || flashFailed_) && !ended_ && !closed_) {
            auto block = client_.nextBlock(Clock::now());
            if(!block) { break; }
            takeReceived(*block);
        }
        return flashFailed_;
    }

    std::size_t rttWrite(std::uint32_t              index,
                         std::span<std::byte const> data) override {
        // while another client flashes the target nothing goes down (the probe refuses it busy): none taken, the
        // caller keeps the bytes for a later pass - the flashing's end ends this source
        if(closed_ || ended_ || othersFlash_ || data.empty() || index >= opened_.down.size()) {
            return 0;
        }
        auto const  part = data.first(std::min(data.size(), Limit::rttData));
        W::RttWrite write{.ring = static_cast<std::uint8_t>(index), .data = {}};
        write.data.assign(part.begin(), part.end());
        try {
            return asked([&] { return std::uint32_t{client_.call(write).taken}; });
        } catch(Refused const& e) {
            if(!flashedByAnother(e)) { throw; }
            return 0;
        }
    }

    typename Base::Status status() override { return statusNow(blockThere_); }

    /// The probe reads nothing for this printer from now on (its place is kept): what it had read is taken by the
    /// drain that follows.
    void stop() override {
        if(closed_) { return; }
        closeMark_ = asked([&] { return client_.call(W::RttClose{}).mark; });
        closed_    = true;
    }

    /// The same, to answer a reset the firmware announced: the printer stays off the target for `pause` and comes
    /// back on its place behind it (RttClose::resetPause - not back, the probe reads for it). The drain that follows
    /// hands out what was read up to the close; the session ends there for this place.
    void stopForReset(std::chrono::milliseconds pause) override {
        if(closed_) { return; }
        auto const paused = std::chrono::duration_cast<Millis>(pause);
        closeMark_ = asked([&] { return client_.call(W::RttClose{.resetPause = paused}).mark; });
        closed_    = true;
        closedForReset_ = true;
    }

    [[nodiscard]] bool reinitSeen() const override { return reinitSeen_; }

    /// The probe's stream had no room for the drain's passes (RttDrained::complete false): what the rings still hold
    /// is read into the place, in front of whatever comes behind it.
    [[nodiscard]] bool drainLeftSome() const override { return drainLeftSome_; }

    /// The stream brought a boot's end, or the beginning of a boot nobody saw, and this source takes nothing behind
    /// it: what the probe read of the boot that runs now stands in the place for the next source - no drain of this
    /// one reaches it.
    [[nodiscard]] bool endedAtABoot() const override { return reinitSeen_; }

    std::exception_ptr takeFailure() override { return std::exchange(failure_, nullptr); }

    /// With a keeper: what has been handed out until now, as a snapshot of the place, and what the reader calls once
    /// the lines made of it are in the log file (with the bytes of each ring still unfinished in its decoder). One
    /// behind every read that handed something out - so every line of the log has one right behind it - and one
    /// every snapshotEvery besides: the log file's rows are written by these (LogFiles::flushOnlyWhenAsked), and a
    /// place that waited for unfinished bytes moves on.
    std::function<void(std::vector<uc_log::printer::Unfinished> const&,
                       std::optional<uc_log::printer::WrittenLog> const&)>
    handedOut() override {
        auto const& keeper = resume_.keeper;
        if(!keeper) { return {}; }
        auto const now   = Clock::now();
        bool const moved = handedBytes_ != snapshotBytes_ || resume_.had != snapshotHad_;
        if(!moved && now - lastSnapshot_ < snapshotEvery) { return {}; }
        lastSnapshot_     = now;
        snapshotBytes_    = handedBytes_;
        snapshotHad_      = resume_.had;
        auto const number = keeper->snapshot(placeNow());
        return [keeper, number](std::vector<uc_log::printer::Unfinished> const&   unfinished,
                                std::optional<uc_log::printer::WrittenLog> const& log) {
            // (a failed write: the place stays where it was, the next snapshot tries again)
            if(log) { keeper->written(number, unfinished, *log); }
        };
    }

    /// The epoch of the bytes this source hands out: the one its place stood in when it began.
    [[nodiscard]] std::optional<std::uint32_t> sessionEpoch() const override { return startEpoch_; }

    /// The words behind that epoch as its session began (RttSession::boots): which boot the bytes are, by its count.
    [[nodiscard]] std::optional<uc_log::printer::SessionBoots> sessionBoots() const override {
        if(!startBoots_) { return std::nullopt; }
        return uc_log::printer::SessionBoots{.logged = startBoots_->logged,
                                             .check  = startBoots_->check};
    }

    [[nodiscard]] std::uint32_t upSize(std::size_t index) const override {
        return index < opened_.up.size() ? opened_.up[index].size : 0U;
    }

    /// A new place in a session of the pump that told nothing of the ring yet (a place kept has a backlog in front).
    [[nodiscard]] bool beginsAtReadOffset(std::size_t index) const override {
        return !resumed_ && !opened_.staleSkipped && index < opened_.told.size()
            && opened_.told[index] == 0;
    }

    /// The probe cut the ring's last block handed out (RttData::more: the pump tells a ring in blocks of at most
    /// Limit::rttData and a pass takes what it has room and time for), or bytes of the ring wait here for the next
    /// read's out. Not behind the stream's end: what a session that is over left behind does not come.
    [[nodiscard]] bool moreToCome(std::size_t index) const override {
        for(auto const& piece : queue_) {
            if(piece.end && piece.ring == index && piece.handed != piece.bytes.size()) {
                return true;
            }
        }
        return !ended_ && index < resume_.more.size() && resume_.more[index] != 0;
    }

    [[nodiscard]] bool takeHole(std::size_t index) override {
        return index < holes_.size() && std::exchange(holes_[index], char{}) != 0;
    }

    [[nodiscard]] std::optional<std::uint32_t> staleSkipped() const override {
        return opened_.staleSkipped;
    }

    [[nodiscard]] std::optional<uc_log::printer::LandedReadOffset> landed() const override {
        return landed_;
    }

private:
    // A block of the pump taken from the stream, until it is done with: a ring's bytes on their way to the reader,
    // or a block whose news was taken when it came (only its place in the stream still counts).
    struct Piece {
        std::uint64_t          position{};
        std::size_t            ring{};
        std::vector<std::byte> bytes{};
        std::size_t            handed{};
        /// A session of the pump begins here: the offsets handed out count from 0 behind it.
        std::optional<W::RttSession> begins{};
        /// The pump's session ends here.
        bool ends{};
        /// A block of a ring's bytes: the ring's offset behind them.
        std::optional<std::uint32_t> end{};
        bool                         began{};   // a session of the pump began with it
        bool                         more{};    // a block of a ring's bytes: RttData::more
        /// A session that begins here reads on in the rings of the session before it (goesOn()).
        bool goesOn{};
        /// Bytes of its ring are missing in front of it (they went with a killed printer).
        bool hole{};
        /// The boot that runs begins with it behind a hole: it needs the strings of the image that runs.
        bool running{};
        /// Nothing of it is handed out here, nor of what stands behind it: it is the next source's.
        bool nexts{};
        /// The block as it came, and where the block behind it begins: what goes to the next source where this one
        /// ends before it is done with it.
        W::Block      raw{};
        std::uint64_t next{};
    };

    // What the session is opened with (RttOpen).
    struct Opening {
        std::uint32_t block{};
        std::uint8_t  buffers{};
        std::uint32_t epochAt{};
        std::uint32_t announcedAt{};
    };

    ProbeRtt(Client& client     UC_LOG_LIFETIMEBOUND,
             W::RttOpened       opened,
             Opening            opening,
             bool               asked,
             NameRead nameRead  UC_LOG_LIFETIMEBOUND,
             MessageF say       UC_LOG_LIFETIMEBOUND,
             MessageF sayError  UC_LOG_LIFETIMEBOUND,
             PumpResume& resume UC_LOG_LIFETIMEBOUND)
      : client_{client}
      , opened_{std::move(opened)}
      , nameRead_{std::move(nameRead)}
      , say_{std::move(say)}
      , sayError_{std::move(sayError)}
      , resume_{resume}
      , resumed_{asked && opened_.resumed} {
        if(!resumed_) {
            if(asked) { sayWhatWasNotKept(); }
            sayWhereItBegins();
            // a new place: it begins where the probe placed it (RttOpened::told); the keeper stays
            resume_.token   = opened_.token;
            resume_.had     = std::nullopt;
            resume_.said    = std::nullopt;
            resume_.session = opened_.session;
            resume_.epoch   = opened_.epoch;
            resume_.fenced  = opened_.fenced;
            resume_.boots   = opened_.boots;
            if(!resume_.read) { resume_.read = nothingReadYet(opened_.boots, opened_.epoch); }
            resume_.between = false;
            resume_.handed  = {opened_.told.begin(), opened_.told.end()};
            resume_.serial  = client.welcome().serial;
            resume_.run     = client.welcome().run;
            resume_.received.reset();
            resume_.next.reset();
            resume_.carried
              .clear();   // (the old place's: what the probe had read for it went with it, said above)
            resume_.carry.clear();
            resume_.more.clear();
            resume_.strings.reset();
            resume_.image.reset();
            resume_.placesImage = false;
            resume_.logRings.clear();
        } else if(resume_.fromFile || !resume_.carried.empty()) {
            holesPossible_ = true;
            expectAt_      = resume_.next;
        }
        resume_.block       = opening.block;
        resume_.buffers     = opening.buffers;
        resume_.epochAt     = opening.epochAt;
        resume_.announcedAt = opening.announcedAt;
        resume_.closed      = false;
        resume_.fromFile    = false;
        resume_.handed.resize(opened_.up.size());
        expected_ = resume_.handed;
        resume_.more.resize(expected_.size());
        session_ = resume_.session;
        epoch_   = resume_.epoch;
        fenced_  = resume_.fenced;
        between_ = resume_.between;
        // between two sessions the place's next bytes are those of the next session in its backlog - the one this open
        // began or joined only where the place had caught up: a place kept while the probe read on through boots for
        // it lags sessions behind (its next boot's end then made the reader wait for an epoch other than the newest
        // session's, for ever when the target boots no more). That session's RttSession block comes first in the
        // backlog (a kept place gets every session's block): its epoch is taken there (took); until then the open's.
        if(between_ ? opened_.fenced : fenced_) {
            startEpoch_ = between_ ? opened_.epoch : epoch_;
            startBoots_ = between_ ? opened_.boots : resume_.boots;
        }
        startAtSession_ = between_;
        if(resume_.keeper) { resume_.keeper->reads(placeNow().id()); }
        unknownOffset_.assign(expected_.size(), 0);
        takeCarried();
    }

    // The place as it stands, with every block handed out so far.
    [[nodiscard]] KeptPlace placeNow() const {
        return KeptPlace{.serial      = resume_.serial,
                         .run         = resume_.run,
                         .block       = resume_.block,
                         .target      = {},
                         .token       = resume_.token,
                         .had         = resume_.had,
                         .next        = resume_.next,
                         .said        = resume_.said,
                         .session     = resume_.session,
                         .epoch       = resume_.epoch,
                         .fenced      = resume_.fenced,
                         .between     = resume_.between,
                         .boots       = resume_.boots,
                         .read        = resume_.read,
                         .handed      = resume_.handed,
                         .more        = resume_.more,
                         .carry       = {},
                         .strings     = resume_.strings,
                         .image       = resume_.image,
                         .buffers     = resume_.buffers,
                         .epochAt     = resume_.epochAt,
                         .announcedAt = resume_.announcedAt,
                         .logRings    = resume_.logRings,
                         .log         = {}};
    }

    // Whose strings the boot needs that this source hands out: the image's that runs, the one's the place names, or not
    // known.
    enum class WhoseBoot : std::uint8_t { running, places, unknown };

    // `strings`: the catalog the source begins with, the one of the image that runs.
    WhoseBoot whoseBoot(std::optional<std::uint64_t> strings) {
        auto const runs = W::RttSession{.number = opened_.session,
                                        .epoch  = opened_.epoch,
                                        .fenced = opened_.fenced,
                                        .boots  = opened_.boots};
        auto const boot = resume_.between ? nextBoot(runs)
                                          : std::optional{
                                              W::RttSession{.number = resume_.session,
                                                            .epoch  = resume_.epoch,
                                                            .fenced = resume_.fenced,
                                                            .boots  = resume_.boots}
        };
        if(boot && boot->number == runs.number) { return WhoseBoot::running; }
        auto const image     = boot ? BootImage::of(boot->boots, boot->epoch) : std::nullopt;
        auto const ofRunning = sameImage(image, BootImage::of(runs.boots, runs.epoch));
        if(ofRunning.value_or(false)) { return WhoseBoot::running; }
        // (a place inside a boot: its strings are that boot's, unless that is known to be wrong - KeptPlace::stringsFit)
        if(sameImage(image, resume_.image).value_or(!resume_.between)) { return WhoseBoot::places; }
        return strings == resume_.strings && !ofRunning ? WhoseBoot::running : WhoseBoot::unknown;
    }

    // The place stands between two boots: the beginning of the next one (its RttSession block, which every kept place
    // gets) - the one that `runs`, where the place stands right in front of it; nullopt: it did not come.
    std::optional<W::RttSession> nextBoot(W::RttSession const& runs) {
        if(runs.number - resume_.session == 1) { return runs; }
        auto const deadline = Clock::now() + markTimeout;
        while(startAtSession_ && !ended_) {
            auto const block = client_.nextBlock(deadline);
            if(!block) { return std::nullopt; }
            takeReceived(*block);
        }
        for(auto const& piece : queue_) {
            if(piece.begins) { return piece.begins; }
        }
        return std::nullopt;
    }

    // The blocks taken are in the journal (PlaceKeeper::journal).
    void journal() {
        if(resume_.keeper) { resume_.keeper->journal(); }
    }

    // What the source before took and did not do with comes first (the probe hands out what stands behind it).
    void takeCarried() {
        while(!resume_.carried.empty() && !ended_) {
            auto carried = std::move(resume_.carried.front());
            resume_.carried.pop_front();
            take(carried.block, carried.next, true);
        }
    }

    // A new place the probe could not begin at a record boundary (RttOpened::start): why, once.
    void sayWhereItBegins() {
        constexpr std::string_view what{
          ": a ring's first bytes may be the end of a record, which the decoder drops"};
        switch(opened_.start) {
        case PlaceStart::kept:
        case PlaceStart::record: return;
        case PlaceStart::readBefore:
            say_(
              fmt::format("the probe's session began on the read offsets a reader before it left "
                          "(its own last session or another debugger), not known to stand at a "
                          "record boundary{}",
                          what));
            return;
        case PlaceStart::behind:
            say_(
              fmt::format("the probe knew no record boundary to begin this printer's log at (the "
                          "target logs faster than the probe catches up){}",
                          what));
            return;
        }
    }

    // The probe gave a new place where the one named was asked for: what that means for the log.
    void sayWhatWasNotKept() {
        if(resume_.fromFile) {
            sayError_(
              "⚠ the probe no longer kept the place the printer before this one left (it keeps a "
              "place for minutes at most): what it had read of the log for that printer and that "
              "printer did not write is lost");
            return;
        }
        // counted in the pump's session: how much went by over a boot of the target is not known
        bool const    counted = opened_.session == resume_.session;
        std::uint32_t missed{};
        for(std::size_t i = 0; counted && i != std::min(opened_.told.size(), resume_.handed.size());
            ++i)
        {
            missed += opened_.told[i] - resume_.handed[i];
        }
        if(!resume_.closed) {
            sayError_(fmt::format(
              "⚠ the probe kept nothing for this printer over the lost connection: what it "
              "had read of the log and this printer did not have yet is lost{}",
              counted
                ? fmt::format(", {} byte{}", missed, missed == 1 ? "" : "s")
                : std::string{" (the target started again meanwhile: how much is not known)"}));
            return;
        }
        // it had everything up to its close; what the probe read since, for other clients, went by
        if(missed != 0) {
            sayError_(
              fmt::format("⚠ {} byte{} of the log were read by the probe for other clients "
                          "while this printer was away, and the probe did not keep them",
                          missed,
                          missed == 1 ? "" : "s"));
        }
    }

    [[nodiscard]] typename Base::Status statusNow(bool running) const {
        typename Base::Status s{};
        s.isRunning           = running ? 1 : 0;
        s.numUpBuffers        = static_cast<int>(opened_.up.size());
        s.numDownBuffers      = static_cast<int>(opened_.down.size());
        s.numBytesTransferred = transferred_;
        s.numBytesRead        = transferred_;
        return s;
    }

    // What a pass has taken and not handed out yet, against its outs: counted a piece at a time as they come.
    class Waiting {
    public:
        explicit Waiting(typename Base::Outs outs UC_LOG_LIFETIMEBOUND)
          : outs_{outs}
          , held_(outs.size()) {}

        // The bytes of every piece of `queue`, whose pieces counted before are still its first.
        std::size_t count(std::deque<Piece> const& queue) {
            for(; counted_ != queue.size(); ++counted_) {
                auto const& piece = queue[counted_];
                auto const  bytes = piece.bytes.size() - piece.handed;
                bytes_ += bytes;
                if(piece.ring >= outs_.size() || outs_[piece.ring].empty()) { continue; }
                held_[piece.ring] += bytes;
                fillsAnOut_ = fillsAnOut_ || held_[piece.ring] >= outs_[piece.ring].size();
            }
            return bytes_;
        }

        [[nodiscard]] bool fillsAnOut() const { return fillsAnOut_; }

    private:
        typename Base::Outs      outs_;
        std::vector<std::size_t> held_;
        std::size_t              counted_{};
        std::size_t              bytes_{};
        bool                     fillsAnOut_{};
    };

    // `n` more bytes of `piece` are the reader's.
    void handedOut(Piece&      piece,
                   std::size_t n) {
        piece.handed += n;
        handedBytes_ += n;
        // (of an unknown boot nothing is handed out: its bytes go by. A session's beginning is a piece of no bytes: a
        // boot that only began is not read)
        if(n != 0 && !foreign_ && resume_.boots
           && std::ranges::contains(resume_.logRings, static_cast<std::uint32_t>(piece.ring)))
        {
            resume_.read = ReadBoot::of(resume_.epoch, resume_.boots->logged, resume_.boots->check);
        }
        if(piece.end && piece.ring < resume_.more.size() && piece.handed == piece.bytes.size()) {
            resume_.more[piece.ring] = piece.more ? 1U : 0U;
        }
        if(piece.ring < resume_.handed.size() && piece.end) {
            // the ring's offset behind them, not a count: bytes that went by in front of the piece (said once, when
            // it came) are behind the place too - a next connection in the same pump session would say them again
            resume_.handed[piece.ring]
              = *piece.end - static_cast<std::uint32_t>(piece.bytes.size() - piece.handed);
        }
    }

    // `piece` is reached with everything in front of it handed out: where the pump's session ends or begins with it,
    // the place is there now - and what is handed out behind a beginning counts from 0.
    void begun(Piece& piece) {
        if(std::exchange(piece.ends, false)) {
            resume_.between = true;
            // what the session's last blocks left behind does not come
            std::ranges::fill(resume_.more, std::uint8_t{});
        }
        if(piece.begins) {
            // (a session that reads on where the one before stopped brings what that one's last blocks left behind)
            if(!piece.goesOn) { std::ranges::fill(resume_.more, std::uint8_t{}); }
            resume_.session = piece.begins->number;
            resume_.epoch   = piece.begins->epoch;
            resume_.fenced  = piece.begins->fenced;
            resume_.boots   = piece.begins->boots;
            resume_.between = false;
            std::ranges::fill(resume_.handed, 0U);
            piece.begins.reset();
        }
    }

    void takeHoleOf(Piece& piece) {
        if(!std::exchange(piece.hole, false)) { return; }
        if(holes_.size() <= piece.ring) { holes_.resize(piece.ring + 1); }
        holes_[piece.ring] = char{1};
    }

    // The blocks at the front of the queue that are done with leave it; the probe is told how far that is.
    void settle() {
        while(!queue_.empty() && !queue_.front().begins && !queue_.front().ends
              && !queue_.front().nexts && queue_.front().handed == queue_.front().bytes.size())
        {
            auto const& piece = queue_.front();
            resume_.had       = piece.position;
            resume_.next      = piece.next;
            queue_.pop_front();
        }
    }

    // Every piece taken from the stream is handed out whole.
    [[nodiscard]] bool handedAll() const {
        return std::ranges::all_of(queue_, [](Piece const& p) {
            return !p.nexts && p.handed == p.bytes.size();
        });
    }

    // A failed write of the place's file, said.
    void sayKeeperTrouble() {
        if(!resume_.keeper) { return; }
        if(auto const trouble = resume_.keeper->takeTrouble()) {
            sayError_(fmt::format("⚠ {}", *trouble));
        }
    }

    // The probe told every block taken from the stream: it keeps none of them for this printer any more. Not after
    // the probe's ProbeRestart (the connection's last block: nothing is said on it). `batched` (a pass of a log that
    // is read on): only every acknowledgeEvery, or once acknowledgeBytes are held. In front of it, always: the blocks
    // are in the journal - before the probe forgets them, and before the decoder has them.
    void acknowledgeReceived(bool batched = false) {
        journal();
        if(restartTold_ || !resume_.received || resume_.received == acknowledged_) { return; }
        auto const now = Clock::now();
        if(batched && acknowledged_ && *resume_.received - *acknowledged_ < acknowledgeBytes
           && now - acknowledgedAt_ < acknowledgeEvery)
        {
            return;
        }
        client_.acknowledge(*resume_.received);
        acknowledged_   = resume_.received;
        acknowledgedAt_ = now;
    }

    // What the file of the printer before holds, once: its place where it is this probe's and this block's (and its
    // run's: run() compares that), else said why not.
    static void takeFile(Client const&   client,
                         std::uint32_t   block,
                         PumpResume&     resume,
                         MessageF const& sayError) {
        auto const kept = resume.keeper->takeFile();
        if(!kept) { return; }
        auto const rest = resume.keeper->takeRest();
        auto const file = resume.keeper->file();
        if(!*kept) {
            sayError(fmt::format("⚠ {}: this printer's log begins at a new place", kept->error()));
            return;
        }
        auto const& place = **kept;
        if(place.serial != client.welcome().serial) {
            sayError(
              fmt::format("⚠ {} is the place at another probe ({:08X}; this one is {:08X}): "
                          "this printer's log begins at a new place",
                          file.string(),
                          place.serial,
                          client.welcome().serial));
            return;
        }
        if(place.target != resume.keeper->target()) {
            sayError(
              fmt::format("⚠ {} is the place on another target ({}; this printer's is {}): "
                          "this printer's log begins at a new place",
                          file.string(),
                          place.target,
                          resume.keeper->target()));
            return;
        }
        if(place.block != block && !place.strings) {
            sayError(
              fmt::format("⚠ {} is the place in another control block ({:#010x}; the image's "
                          "is at {:#010x}): this printer's log begins at a new place",
                          file.string(),
                          place.block,
                          block));
            return;
        }
        resume = PumpResume{.token       = place.token,
                            .block       = place.block,
                            .had         = place.had,
                            .said        = place.said,
                            .session     = place.session,
                            .epoch       = place.epoch,
                            .fenced      = place.fenced,
                            .boots       = place.boots,
                            .read        = place.read,
                            .between     = place.between,
                            .handed      = place.handed,
                            .closed      = false,
                            .serial      = place.serial,
                            .run         = place.run,
                            .fromFile    = true,
                            .keeper      = resume.keeper,
                            .received    = place.had,
                            .next        = place.next,
                            .carried     = {},
                            .strings     = place.strings,
                            .image       = place.image,
                            .logRings    = place.logRings,
                            .buffers     = place.buffers,
                            .epochAt     = place.epochAt,
                            .announcedAt = place.announcedAt,
                            .more        = place.more,
                            .carry       = place.carry};
        // what the printer before had received behind it comes in front of what the probe holds
        for(auto const& from : rest) {
            PumpResume::Received received{.block = {}, .next = from.next()};
            // (read once already, by the replay that left it)
            if(!Frame::take(std::span{from.frame}, received.block)) { break; }
            resume.carried.push_back(std::move(received));
        }
    }

    // A request the probe refuses while its stream has no room (busy): the stream's blocks are taken - that is the
    // room - and it is asked again. Not when the stream has told that another client flashes the target: that busy
    // lasts until its end (flashedByAnother).
    template<typename Ask>
    std::uint32_t asked(Ask const& ask) {
        for(int tries = 0;; ++tries) {
            try {
                return ask();
            } catch(Refused const& e) {
                if(e.why != Failure::busy || tries == busyTries || othersFlash_) { throw; }
            }
            auto block = client_.nextBlock(Clock::now() + busyPause);
            while(block && !ended_) {
                takeReceived(*block);
                block = client_.nextBlock(Clock::now());
            }
            acknowledgeReceived();
            settle();
        }
    }

    // Blocks until the mark `mark` has come by - or the pump's session ended in front of it; 0: there is none to
    // wait for.
    void readToMark(std::uint32_t mark) {
        if(mark == 0) { return; }
        auto const deadline = Clock::now() + markTimeout;
        while(lastMark_ != mark && !ended_) {
            auto const block = client_.nextBlock(deadline);
            if(!block) {
                throw LinkError{
                  fmt::format("the probe's stream did not bring the mark {} within {} ms",
                              mark,
                              markTimeout.count())};
            }
            takeReceived(*block);
        }
    }

    // A refusal because another client of the probe flashes the target (Wire.hpp FlashBegin: the target is its alone
    // until its FlashEnd), as far as the stream has told it.
    [[nodiscard]] bool flashedByAnother(Refused const& e) const {
        return e.why == Failure::busy && othersFlash_;
    }

    // A block the client brought: where the block behind it begins is its position and its frame's bytes.
    void takeReceived(W::Block const& block) {
        take(block, block.position.value_or(0) + client_.lastBlockBytes(), false);
    }

    // `next`: where the block behind `block` begins in the stream; `carried`: it comes from the source before.
    void take(W::Block const& block,
              std::uint64_t   next,
              bool            carried) {
        // a block of the pump this printer has already: done with, or (from the probe) taken before - the probe
        // hands one again only where it did not hear the acknowledgement of a connection that went
        if(block.position) {
            auto const had
              = carried ? resume_.had : (resume_.received ? resume_.received : resume_.had);
            if(had && *block.position <= *had) { return; }
            // behind a place read from the file of a printer before, in the blocks of its journal and up to the first
            // one from the probe: blocks between two of them were taken by that printer and are not in its log - it was
            // killed
            if(auto const expected = std::exchange(expectAt_, std::nullopt);
               expected && *block.position > *expected)
            {
                auto const missing = resume_.keeper
                                     ? resume_.keeper->unsaid(*expected, *block.position)
                                     : *block.position - *expected;
                if(missing != 0) {
                    sayError_(fmt::format(
                      "⚠ the printer before this one ended without writing {} bytes of the probe's "
                      "stream it had received (it was killed, and its journal does not have them): "
                      "that part of the log is lost, but for lines of it the log file has "
                      "already - the log goes on behind it, its first bytes perhaps inside a "
                      "record",
                      missing));
                    if(resume_.keeper) { resume_.keeper->saidHole(*block.position); }
                }
                std::ranges::fill(unknownOffset_, char{1});
                goesOnIn_    = fenced_ && !between_ ? std::optional{epoch_} : std::nullopt;
                behindAHole_ = true;
                // (a boot in what was lost is not seen: the next session's beginning is no boot nobody saw)
                between_ = true;
            }
            if(carried && holesPossible_) {
                expectAt_ = next;
            } else {
                holesPossible_ = false;
            }
            if(!resume_.received || *block.position > *resume_.received) {
                resume_.received = block.position;
            }
            if(!carried && resume_.keeper) {
                resume_.keeper->received(*block.position, client_.lastBlockFrame());
            }
        }
        // a block that is not the pump's (what a session did, a gap) has no place in its stream
        if(!block.position) {
            if(auto const* const event = std::get_if<W::SessionEvent>(&block.body)) {
                if(event->what == SessionChange::resetBegin) {
                    say_(fmt::format("another client of the probe ({:?}) resets the target",
                                     event->client));
                } else if(event->what == SessionChange::flashFailed) {
                    // What the flash holds is no image (its first sector may be erased): nothing to check, nothing to
                    // read - the log waits on as during the flashing, until a flashing that ends or a reset.
                    othersFlash_ = true;
                    flashFailed_ = true;
                    sayError_(fmt::format(
                      "another client of the probe ({:?}) did not finish flashing the target: "
                      "the log waits for a flashing or a reset",
                      event->client));
                } else if(event->what == SessionChange::resetEnd && flashFailed_) {
                    say_(fmt::format(
                      "another client of the probe ({:?}) has reset the target behind a flashing "
                      "that failed: a new RTT session, whose firmware check says which image runs",
                      event->client));
                    reinitSeen_  = true;
                    ended_       = true;
                    othersFlash_ = false;
                    flashFailed_ = false;
                } else if(event->what == SessionChange::flashBegin) {
                    othersFlash_ = true;
                    say_(
                      fmt::format("another client of the probe ({:?}) flashes the target: the "
                                  "log waits until it is done",
                                  event->client));
                } else if(event->what == SessionChange::flashEnd) {
                    // Another image may run from here on, and the flashing used the target's RAM: as after a
                    // reset from outside, this source ends, and the next session begins with the firmware check.
                    say_(fmt::format(
                      "another client of the probe ({:?}) has flashed the target: a new "
                      "RTT session, whose firmware check says which image runs",
                      event->client));
                    reinitSeen_  = true;
                    ended_       = true;
                    othersFlash_ = false;
                    flashFailed_ = false;
                }
            } else if(auto const* const restart = std::get_if<W::ProbeRestart>(&block.body)) {
                say_(restart->why == Restart::update
                       ? "the probe starts a new firmware of its own: its connections end"
                       : "the probe restarts, asked by a client: its connections end");
                // the last block of the connection: nothing more is taken from it (its next read would find it
                // closed and take the blocks of that pass with it), nothing acknowledged on it; the session ends at
                // the reader's next call to the probe
                restartTold_ = true;
                ended_       = true;
            } else if(auto const* const gap = std::get_if<W::RttEvent>(&block.body)) {
                if(gap->what == RttChange::gap) {
                    sayError_(
                      fmt::format("⚠ the probe's stream went by this printer: {} bytes of "
                                  "blocks not received",
                                  gap->bytes));
                }
            } else if(profile_ != nullptr) {
                profile_->take(block);
            }
            return;
        }
        Piece piece{.position = *block.position,
                    .ring     = 0,
                    .bytes    = {},
                    .handed   = 0,
                    .begins   = {},
                    .ends     = false,
                    .end      = std::nullopt,
                    .began    = false,
                    .more     = false,
                    .goesOn   = false,
                    .hole     = false,
                    .running  = false,
                    .nexts    = false,
                    .raw      = block,
                    .next     = next};
        // what comes again after a connection was lost is not said again
        bool const news = !resume_.said || piece.position > *resume_.said;
        std::visit([&](auto const& body) { took(body, piece, news); }, block.body);
        if(news) { resume_.said = piece.position; }
        queue_.push_back(std::move(piece));
    }

    void took(W::RttData const& data,
              Piece&            piece,
              bool              news) {
        if(data.ring >= expected_.size()) { return; }
        auto const whose = whoseBytes(data);
        if(whose != WhoseBytes::expected && !between_) {
            // (a place that never had a block does not know where its first one stands: no hole was seen)
            if(news) {
                sayError_(
                  "⚠ the printer before this one ended without writing the beginning of a "
                  "boot it had received (it was killed, and its journal does not have it): "
                  "that part of the log is lost");
            }
            between_     = true;
            behindAHole_ = true;
        }
        if(whose == WhoseBytes::running) {
            // its beginning went with a killed printer: it is the boot the open told of
            if(!stringsRun_) {
                endsHere(piece);
                return;
            }
            piece.running = true;
            took(W::RttSession{.number = opened_.session,
                               .epoch  = opened_.epoch,
                               .fenced = opened_.fenced,
                               .boots  = opened_.boots},
                 piece,
                 news);
            std::ranges::fill(unknownOffset_, char{1});
        } else if(whose == WhoseBytes::unknown) {
            leaveOut(data, piece, news);
            return;
        }
        auto&      expected = expected_[data.ring];
        auto const size     = static_cast<std::uint32_t>(data.data.size());
        // behind blocks a killed printer took with it: the ring's offset is taken from here on
        if(data.ring < unknownOffset_.size() && std::exchange(unknownOffset_[data.ring], char{})) {
            // (bytes of another session: their offset says nothing of what is missing in front)
            piece.hole = data.offset != expected || goesOnIn_ != data.epoch;
            expected   = data.offset;
        }
        piece.ring = data.ring;
        piece.end  = data.offset + size;
        piece.more = data.more;
        // where the block stands against what is expected of its ring, modulo 2^32: behind it bytes are missing, in
        // front of it the block brings bytes that are had already (it comes again after a lost connection)
        auto const    ahead = static_cast<std::int32_t>(data.offset - expected);
        std::uint32_t have{};
        if(ahead > 0) {
            piece.hole = true;
            if(news) {
                sayError_(
                  fmt::format("⚠ RTT up ring {}: {} bytes the probe read did not reach "
                              "this printer (they went by on the probe's stream)",
                              data.ring,
                              ahead));
            }
        } else {
            have = std::min(size, static_cast<std::uint32_t>(-ahead));
        }
        if(have == size) { return; }
        expected = data.offset + size;
        transferred_ += size - have;
        piece.bytes.assign(data.data.begin() + static_cast<std::ptrdiff_t>(have), data.data.end());
    }

    // Whose bytes a ring's block brings: those of the boot the stream stands in, whose beginning was there - or, where a
    // killed printer took that with it, the ones of the boot that runs or of one nothing is known of.
    enum class WhoseBytes : std::uint8_t { expected, running, unknown };

    [[nodiscard]] WhoseBytes whoseBytes(W::RttData const& data) const {
        if(!fenced_) {
            // (no epoch to tell by: the same session is the same image as far as the probe knows)
            return !between_ || !behindAHole_ || opened_.session == session_ ? WhoseBytes::expected
                                                                             : WhoseBytes::unknown;
        }
        if(data.epoch == epoch_) { return WhoseBytes::expected; }
        return opened_.fenced && data.epoch == opened_.epoch ? WhoseBytes::running
                                                             : WhoseBytes::unknown;
    }

    // This source ends in front of `piece`, as at a boot: what comes is the next one's, with the strings it needs.
    void endsHere(Piece& piece) {
        if(startAtSession_ || (opened_.fenced && startEpoch_ == opened_.epoch)) {
            startEpoch_.reset();
            startBoots_.reset();
        }
        reinitSeen_ = true;
        ended_      = true;
        between_    = true;
        piece.ends  = true;
        piece.nexts = true;
        piece.begins.reset();
    }

    // Bytes that no strings are known for: they go by, and are said - the first at once, all of them where their boot
    // ends or the next one begins. Of an image without the epoch no block behind says when that is: a new place.
    void leaveOut(W::RttData const& data,
                  Piece&            piece,
                  bool              news) {
        expected_[data.ring] = data.offset + static_cast<std::uint32_t>(data.data.size());
        piece.ring           = data.ring;
        piece.end            = expected_[data.ring];
        piece.ends           = true;
        if(news) {
            if(leftOut_ == 0) {
                sayError_(
                  "⚠ the probe holds the log of a boot whose beginning went with the printer "
                  "before this one: which image's strings it needs is not known, it is left out");
            }
            leftOut_ += data.data.size();
        }
        if(opened_.fenced) { return; }
        sayLeftOut();
        sayError_(
          "⚠ where that boot ends is not known either: this printer's log begins at a new "
          "place, what the probe still held for this one is lost");
        resume_.token = 0;
        endsHere(piece);
    }

    void sayLeftOut() {
        if(auto const bytes = std::exchange(leftOut_, 0); bytes != 0) {
            sayError_(fmt::format("⚠ {} bytes of the log of that boot were left out", bytes));
        }
    }

    void took(W::RttSession const& session,
              Piece&               piece,
              bool /*news*/) {
        sayLeftOut();
        // Behind a hole the boots that went with it were not looked at: one that is neither the place's nor the one
        // whose strings this source has is the next source's, which finds out whose it is (whoseBoot).
        bool const other = behindAHole_ && !startAtSession_ && between_
                        && goesOnIn_ != std::optional{session.epoch};
        bool const runs  = session.fenced && opened_.fenced && session.epoch == opened_.epoch;
        if(other && runs) {
            if(!stringsRun_) {
                endsHere(piece);
                return;
            }
            piece.running = true;
        }
        behindAHole_ = false;
        // The pump begins a session whenever its first client opens RTT: after a boot it saw (the session before
        // ended in the stream), after nobody was there to read for - and after a boot nobody saw, while this
        // printer was away. That one is known by its epoch, and is the end of this source as the boot the pump sees
        // is: what it handed out is the old boot's, the next source begins with the new one.
        bool const onFromBefore = !between_ && fenced_ && session.fenced;
        bool const boot         = onFromBefore && session.epoch != epoch_;
        // The same boot, and no end told between: the session before ended with its last client's close (a printer
        // that stopped; RttPump::stop), and this one reads the same rings on from the read offsets that one left -
        // inside a record where its last pass was cut. The record's tail comes with this session's first block of
        // that ring: more is still to come (moreToCome), the head a printer before left unfinished is not stuck. (At
        // another epoch the source ends here - boot - and what more was said of a ring is never asked again: no epoch
        // test of its own.)
        piece.goesOn = onFromBefore;
        session_     = session.number;
        epoch_       = session.epoch;
        fenced_      = session.fenced;
        between_     = false;
        goesOnIn_.reset();
        std::ranges::fill(expected_, 0U);
        piece.begins = session;
        piece.began  = true;
        if(std::exchange(startAtSession_, false)) {
            startEpoch_ = session.fenced ? std::optional{session.epoch} : std::nullopt;
            startBoots_ = session.fenced ? session.boots : std::nullopt;
        }
        if(boot || (other && !runs)) {
            reinitSeen_ = true;
            ended_      = true;
        }
    }

    void took(W::RttEvent const& event,
              Piece&             piece,
              bool               news) {
        switch(event.what) {
        case RttChange::reinit:
            sayLeftOut();
            // Opened between two sessions, and the next one's beginning has not come: the end told here is that of
            // the session the place had left - the one the printer ended itself with its reset
            // (ProbeTransport::bootReplaced) while the pump still ran it, read by another client or kept for one
            // away; the pump tells its end to every place it keeps. The source ends there as at any end, but in no
            // session of its own: the open's epoch is the newest boot's, and a reader told that one as the epoch
            // of the session that ended waited for a boot with another - for ever where the target boots no more.
            if(startAtSession_) {
                startEpoch_.reset();
                startBoots_.reset();
            }
            reinitSeen_ = true;
            ended_      = true;
            between_    = true;
            piece.ends  = true;
            break;
        case RttChange::offsetsOutOfRange:
            sayLeftOut();
            ended_     = true;
            between_   = true;
            piece.ends = true;
            if(!failure_) {
                failure_ = std::make_exception_ptr(std::runtime_error{
                  fmt::format("RTT up ring {}: offsets out of range", event.ring)});
            }
            break;
        case RttChange::blockGone: blockThere_ = false; break;
        case RttChange::blockBack: blockThere_ = true; break;
        case RttChange::lost:
            if(news) {
                sayError_(
                  fmt::format("⚠ {} byte{} of the log lost at the probe: a memory access "
                              "failed behind the read offset that covers them",
                              event.bytes,
                              event.bytes == 1 ? "" : "s"));
            }
            break;
        case RttChange::heldInReset:
            if(news) {
                say_(
                  "the target does not come out of a reset: its core is held in it, or its "
                  "memory holds nothing but zeros since - no log until that ends, the probe "
                  "looks on");
            }
            break;
        case RttChange::resetOver:
            if(news) { say_("the target's reset is over: its memory answers again"); }
            break;
        case RttChange::mark: lastMark_ = event.bytes; break;
        case RttChange::gap:  break;   // (told outside the pump's stream)
        }
    }

    void took(W::RttLanded const& l,
              Piece& /*piece*/,
              bool /*news*/) {
        landed_ = uc_log::printer::LandedReadOffset{
          .ring        = l.ring,
          .staleOffset = l.staleOffset,
          .writeOffset = l.writeOffset,
          .size        = l.size,
          .window      = std::chrono::duration_cast<std::chrono::microseconds>(l.window)};
    }

    // not the pump's: they have no place in its stream and do not come here with one (a profile's go to its sum
    // where the blocks without a place are looked at)
    // It stands in front of the blocks it is about: the lines missing there follow. Said now or, with what else comes
    // until then, by a later pass (HeldNews).
    void took(W::RttHeld const& held,
              Piece& /*piece*/,
              bool news) {
        if(!news) { return; }
        resume_.held.add(held);
        if(auto const text = resume_.held.due(Clock::now())) { sayError_(*text); }
    }

    void took(W::TargetEvent const&,
              Piece&,
              bool) {}

    void took(W::SessionEvent const&,
              Piece&,
              bool) {}

    void took(W::StreamOpened const&,
              Piece&,
              bool) {}

    void took(W::ProfileCounts const&,
              Piece&,
              bool) {}

    void took(W::ProfileSamples const&,
              Piece&,
              bool) {}

    void took(W::ProfileEnded const&,
              Piece&,
              bool) {}

    void took(W::ProbeRestart const&,
              Piece&,
              bool) {}

    static constexpr std::chrono::milliseconds busyPause{5};
    /// How often the place is snapshot for the log file while nothing new is handed out: the log file's rows
    /// written as often as the printer's log files write them by themselves (printer/LogFiles.hpp flushPeriod).
    static constexpr std::chrono::milliseconds snapshotEvery{100};

    Client&                             client_;
    W::RttOpened                        opened_;
    NameRead                            nameRead_;
    MessageF                            say_;
    MessageF                            sayError_;
    PumpResume&                         resume_;
    ProfileSum*                         profile_{};   // nullptr: nobody adds a profile up
    std::deque<Piece>                   queue_;       // in the stream's order
    std::vector<std::uint32_t>          expected_;    // by up ring: the offset its next block has
    std::vector<std::vector<std::byte>> drained_;
    std::uint32_t                       session_{};   // the pump's session the stream is in
    std::uint32_t                       transferred_{};
    std::uint32_t                       lastMark_{};
    std::uint32_t                       closeMark_{};
    bool                                closed_{};   // RttClose is answered
    bool closedForReset_{};   // ... and it was for a reset the firmware announced (stopForReset)
    bool ended_{};            // nothing more is taken from the stream
    bool restartTold_{};      // the probe's ProbeRestart is taken: the connection's last block
    // another client flashes the target: its flashBegin taken, its flashEnd not yet
    bool othersFlash_{};
    // ... or its flashFailed taken: no image to read until a flashEnd or a resetEnd
    bool flashFailed_{};
    // where the stream stands: the RTT epoch of the pump's session it is in, or between two sessions
    std::uint32_t                epoch_{};
    bool                         fenced_{};
    bool                         between_{};
    std::optional<std::uint32_t> startEpoch_{};
    std::optional<BootWords>     startBoots_{};   // with startEpoch_
    bool                         blockThere_{true};
    bool                         reinitSeen_{};
    // the last drain's passes did not reach every write offset (drainLeftSome)
    bool                                             drainLeftSome_{};
    std::exception_ptr                               failure_{};
    std::optional<uc_log::printer::LandedReadOffset> landed_{};
    // with a keeper: what was handed out, what the last snapshot saw of it, what the probe was told
    std::uint64_t                handedBytes_{};
    std::uint64_t                snapshotBytes_{};
    std::optional<std::uint64_t> snapshotHad_{};
    Clock::time_point            lastSnapshot_{};
    std::optional<std::uint64_t> acknowledged_{};
    Clock::time_point            acknowledgedAt_{};
    bool                         resumed_{};   // the place asked for was kept
    // nothing is handed out: the session is in front of a replaced image's (begins)
    bool foreign_{};
    // opened between two sessions: startEpoch_ is the next RttSession block's (took)
    bool startAtSession_{};
    // opened on a place from the file of a printer before: where the probe's first block should begin
    std::optional<std::uint64_t> expectAt_{};
    // by up ring: its next block's offset is not known (blocks went with a killed printer)
    std::vector<char> unknownOffset_{};
    // the blocks come from a killed printer's journal still, or are the first behind it (expectAt_)
    bool holesPossible_{};
    // such blocks are missing in front of what comes, until a session begins
    bool behindAHole_{};
    // behind such blocks: the epoch of the session in front of them, until another one begins
    std::optional<std::uint32_t> goesOnIn_{};
    // the strings the bytes are decoded with are those of the image that runs (begins)
    bool stringsRun_{true};
    // bytes of a boot nothing is known of, gone by since the last session's beginning (leaveOut)
    std::uint64_t leftOut_{};
    // stretches in which the probe could not read the target, not said yet, and when they are said next
    W::RttHeld                       held_{};
    std::optional<Clock::time_point> heldAgainAt_{};
    // by up ring: bytes of it are missing in front of those handed out last (takeHole())
    std::vector<char> holes_{};
};

}   // namespace uc_log::probe
