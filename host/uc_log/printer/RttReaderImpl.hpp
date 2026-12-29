#pragma once

// The member functions of BasicRttReader (RttReader.hpp holds the class with their declarations), its
// Session, and the protocols with state of their own (printer/reader/: the announced resets, the flash gate, the boot
// count, the target ops, the halt capture): included only where the reader is instantiated - printer/ReaderJLink.cpp
// for the J-Link, tests/rtt_reader/rtt_reader_tests.cpp for the host tests' fake transport - so a program that only
// uses the reader compiles none of it. What stays here is the session loop: connect, serve a flash or reset, wait for
// the block, run a session pass by pass, end it, and the recovery ladder.

#include "uc_log/printer/BootLedger.hpp"
#include "uc_log/printer/CortexM.hpp"
#include "uc_log/printer/DecodeWorker.hpp"
#include "uc_log/printer/DirectRtt.hpp"
#include "uc_log/printer/KilledLog.hpp"
#include "uc_log/printer/Le32.hpp"
#include "uc_log/printer/MessageLog.hpp"
#include "uc_log/printer/RttChannel.hpp"
#include "uc_log/printer/RttControlBlock.hpp"
#include "uc_log/printer/RttReader.hpp"
#include "uc_log/printer/RttSource.hpp"
#include "uc_log/printer/reader/AnnouncedResets.hpp"
#include "uc_log/printer/reader/BootCount.hpp"
#include "uc_log/printer/reader/CaptureHalt.hpp"
#include "uc_log/printer/reader/EndedBoot.hpp"
#include "uc_log/printer/reader/FlashGate.hpp"
#include "uc_log/printer/reader/FullRings.hpp"
#include "uc_log/printer/reader/HeldCore.hpp"
#include "uc_log/printer/reader/TargetOps.hpp"

#include <algorithm>
#include <array>
#include <exception>
#include <filesystem>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <optional>
#include <ranges>
#include <variant>

// the reader's protocols that keep state across sessions; created with the reader, gone after its thread
template<typename TransportT>
struct uc_log::printer::reader::Parts {
    FlashGate<TransportT> gate;
    BootCount<TransportT> boots;
    TargetOps<TransportT> ops;

    Parts(MessageLog& messages                              UC_LOG_LIFETIMEBOUND,
          ReaderSink const&                                 sink,
          ImageSource const&                                image,
          ReaderOptions const&                              options,
          typename FlashGate<TransportT>::HealthLook const& healthLook)
      : gate{messages,
             options.flashReady,
             options.flashWindow,
             healthLook}
      , boots{messages,
              image.loggedBoots,
              sink.unreadBoots,
              sink.bootCountRestart}
      , ops{gate} {}
};

template<typename TransportT>
struct BasicRttReader<TransportT>::LogChannel {
    std::uint32_t               upIndex;   // also the channel it is logged as
    uc_log::printer::RttChannel rtt;
};

// How the log of another image than the build's is decoded (takeOtherImage); no rings: it is not.
template<typename TransportT>
struct BasicRttReader<TransportT>::OtherLog {
    std::vector<std::uint32_t> logRings{};
    remote_fmt::FrameCheck     frameCheck{remote_fmt::FrameCheck::either};
};

// What lives for one session: the announced-reset block, the RTT source, the log channels and their decoder, the read
// chunks, the loop's clocks. Built when the session opens, gone when it ends.
template<typename TransportT>
class BasicRttReader<TransportT>::Session {
public:
    Session(BasicRttReader& reader          UC_LOG_LIFETIMEBOUND,
            TransportT& transport           UC_LOG_LIFETIMEBOUND,
            std::unordered_map<std::uint16_t,
                               std::string> strings,
            std::optional<std::uint32_t>    announceBlock,
            std::stop_token const&          stoken,
            std::optional<OtherLog> const&  other = std::nullopt)
      : r{reader}
      , jlink{transport}
      , strings_{std::move(strings)}
      , announce{reader.sink_.messages,
                 transport,
                 announceBlock,
                 stoken}
      , blockInfo{reader.imageSource.block()}
      , rtt{reader.openRttSource(transport,
                                 blockInfo,
                                 announceBlock)}
      , started{rtt->started()}
      , channelMap{other ? mapOf(*other)
                         : uc_log::printer::buildRttChannelMap(
                             *rtt,
                             started,
                             [&reader](std::string_view m) { reader.say(m); },
                             [&reader](std::string_view m) { reader.sayError(m); })}
      , epochFenced{rtt->sessionEpoch().has_value()} {
        if(!other && r.duplexBridge.configure) {
            r.duplexBridge.configure(channelMap.duplexChannels);
        }
        auto const frameCheck = other ? other->frameCheck : r.frameCheckOfImage();
        for(auto const& log : channelMap.logChannels) {
            channels.push_back({log.upIndex, uc_log::printer::RttChannel{}});
            channels.back().rtt.frameCheck = frameCheck;
        }
        takeHandover();
        expectCuts();   // (counts from the ring's oldest byte: behind the bytes handed over)
        allocateChunks();
        if(rtt->keepsPlace()) { keepPlace(other.has_value()); }
    }

    Session(Session const&)            = delete;
    Session& operator=(Session const&) = delete;

    // The session died by an exception (a probe failure), or ended where the target may not have booted yet: what
    // was read is decoded, and the unfinished bytes of each channel - the head of a record whose tail is still in the
    // target - go to the next session with this session's RTT epoch; `cause` completes "the session before ended".
    void keepUnfinished(std::string_view cause) noexcept {
        try {
            decoder.barrier();
            for(auto& ch : channels) { ch.rtt.endCut(); }
        } catch(
          ...) { /* ignored: the session ends on an exception already; the carry below is kept */
        }
        for(auto const& ch : channels) {
            if(auto open = ch.rtt.unfinished(); !open.nothing()) {
                r.handover_.carry[ch.upIndex] = std::move(open);
            }
        }
        if(!r.handover_.carry.empty()) {
            r.handover_.carryEpoch = rtt->sessionEpoch();
            r.handover_.carryCause = cause;
        }
    }

    // The session's first bytes: its boot logged and is read (reader::BootCount) - the boots before it that logged
    // and nobody read are said now, ahead of this boot's lines.
    void noteBootRead() {
        bootNoted = true;
        if(auto const count
           = r.parts_->boots.bootRead(jlink, rtt->sessionEpoch(), rtt->sessionBoots()))
        {
            bootCount = count;
        }
    }

    // At the session's end: a boot noted as read whose bytes gave no line (the session ended on a probe failure
    // before a whole record, the bytes dropped) was not read after all - a boot of the watchdog loop the printer
    // then replaced went uncounted.
    void settleUnprinted() {
        printedAny = printedAny || decoder.takePrinted();
        if(bootNoted && !printedAny && bootCount) { r.parts_->boots.notRead(*bootCount); }
    }

    // Hands what a read took from each log channel's ring to the decoder - an empty item too: the decode times a
    // stuck frame out (RttChannel::drain) and decodes what a channel already holds. A probe failure the read kept
    // is thrown after its bytes are with the decoder: the session ends as on any. `ended`: the session reads no more,
    // what stays unfinished was cut by its end.
    std::size_t decodeRead(std::span<std::span<std::byte> const> read,
                           bool                                  haltedRecently,
                           bool                                  ended) {
        std::size_t bytes = 0;
        for(std::size_t c = 0; c != channels.size(); ++c) {
            auto const upIndex = channels[c].upIndex;
            auto const data    = upIndex < read.size() ? read[upIndex] : std::span<std::byte>{};
            bytes += data.size();
            decoder.push({c,
                          std::vector<std::byte>(data.begin(), data.end()),
                          haltedRecently,
                          rtt->moreToCome(upIndex),
                          rtt->takeHole(upIndex),
                          ended});
        }
        r.rttBytes_ += bytes;
        if(bytes != 0 && !bootNoted) { noteBootRead(); }
        if(auto then = rtt->handedOut()) { afterWritten(std::move(then)); }
        if(auto const failure = rtt->takeFailure()) { std::rethrow_exception(failure); }
        return bytes;
    }

    // `then` once the lines made of everything pushed until now are in the log file, with the bytes of each up
    // ring left unfinished in the channels: behind those items on the decode thread, then behind those lines in
    // the sink.
    void
    afterWritten(std::function<void(std::vector<uc_log::printer::Unfinished> const&,
                                    std::optional<uc_log::printer::WrittenLog> const&)>&& then) {
        decoder.push(uc_log::printer::DecodeWorker::Item{
          .slot           = 0,
          .bytes          = {},
          .haltedRecently = false,
          .moreToCome     = false,
          .behindHole     = false,
          .ended          = false,
          .then           = [this, done = std::move(then)]() mutable {
              auto open = unfinished();
              if(!r.sink_.afterWritten) {
                  done(open, uc_log::printer::WrittenLog{});
                  return;
              }
              r.sink_.afterWritten([written = std::move(done), unfinished = std::move(open)](
                                     std::optional<uc_log::printer::WrittenLog> const& log) {
                  written(unfinished, log);
              });
          }});
    }

    // What each log ring holds now, read whole and decoded after everything read before it (one read per ring
    // ending on a record boundary: a target that floods on does not keep a stopping printer reading); the
    // bytes it read and the bytes of unfinished lines left in the channels.
    std::pair<std::size_t,
              std::size_t>
    drainAll(bool haltedRecently) {
        auto const read = decodeRead(rtt->drain(logOuts), haltedRecently, true);
        decoder.barrier();
        std::size_t unfinished{};
        for(auto const& ch : channels) { unfinished += ch.rtt.buffer.size(); }
        return {read, unfinished};
    }

    BasicRttReader&                                r;
    TransportT&                                    jlink;
    std::unordered_map<std::uint16_t, std::string> strings_;
    // armed first: before the RTT source opens, as before the session (the firmware's wait for the printer)
    uc_log::printer::reader::AnnouncedResets<TransportT>    announce;
    uc_log::printer::RttBlockInfo                           blockInfo;
    std::unique_ptr<uc_log::printer::RttSource<TransportT>> rtt;
    Status                                                  started;
    uc_log::printer::RttChannelMap                          channelMap;
    bool                                                    epochFenced;
    std::vector<LogChannel>                                 channels;
    // A chunk per up ring the session reads, by its index: a log ring's holds the whole ring (the drain takes a
    // ring whole), a duplex ring's what one pass passes on. `passOuts`: what a pass reads, `logOuts`: what a
    // drain reads.
    std::vector<std::vector<std::byte>>    upChunks;
    std::vector<std::span<std::byte>>      passOuts;
    std::vector<std::span<std::byte>>      logOuts;
    std::array<std::byte, duplexChunkSize> duplexOut{};
    // the loop's clocks
    Clock::time_point lastMessage{Clock::now()};
    Clock::time_point lastHaltDetected{};
    Clock::time_point lastHaltPoll{};
    bool              lastPassRead{};   // the pass before read bytes
    Clock::time_point
      lastBytesAt{};   // the last pass that read bytes (busyHaltPoll while within it)
    Clock::time_point nextStallCheck{Clock::now() + stallCheckAfter};
    bool              wasHalted{};
    bool              quietWarned{};
    bool              bootNoted{};   // the session's boot is noted as read (noteBootRead)
    std::optional<uc_log::printer::BootLedger::Count>
         bootCount;      // its count of boots that logged then
    bool printedAny{};   // the decoder gave a line in this session
    // the bytes of each pass are decoded on a thread of their own while the next pass reads
    // (printer/DecodeWorker.hpp); last: it goes before the channels it decodes into, and it is handed an item only
    // after the constructor filled them
    uc_log::printer::DecodeWorker decoder{[this](uc_log::printer::DecodeWorker::Item& item) {
        auto& [upIndex, channel] = channels[item.slot];
        if(item.behindHole) { channel.behindHole(); }
        if(!item.bytes.empty()) { channel.append(item.bytes); }
        return channel.drain(
          r.sink_.entry,
          upIndex,
          strings_,
          [this](std::string_view m, remote_fmt::ParseError kind) {
              if(kind == remote_fmt::ParseError::format) {
                  r.sink_.messages.formatError(m);
              } else {
                  r.sayError(m);
              }
          },
          item.haltedRecently,
          item.moreToCome,
          item.ended);
    }};

private:
    // The channels of a log of another image: as its own session found them (the names of its rings lay in its flash).
    static uc_log::printer::RttChannelMap mapOf(OtherLog const& other) {
        uc_log::printer::RttChannelMap map{};
        for(auto const ring : other.logRings) { map.logChannels.push_back({ring}); }
        return map;
    }

    // By up ring: what its decoder holds of a record that is not whole.
    [[nodiscard]] std::vector<uc_log::printer::Unfinished> unfinished() const {
        std::vector<uc_log::printer::Unfinished> open;
        for(auto const& ch : channels) {
            if(open.size() <= ch.upIndex) { open.resize(ch.upIndex + 1); }
            open[ch.upIndex] = ch.rtt.unfinished();
        }
        return open;
    }

    // Before the first read: the place in the file, with what a printer needs that finds it there (`other`: the
    // strings are the ones it names already).
    void keepPlace(bool other) {
        typename uc_log::printer::RttSource<TransportT>::Beginning beginning{};
        for(auto const& ch : channels) { beginning.logRings.push_back(ch.upIndex); }
        beginning.unfinished = unfinished();
        if(!other && r.imageSource.catalogText) { beginning.strings = r.imageSource.catalogText(); }
        beginning.log = r.writeAll();
        rtt->begins(beginning);
    }

    // The session before died on a probe failure holding the head of a record whose tail is still in the target:
    // it goes in front of this session's first bytes - only if the target has not booted since (the same RTT
    // epoch); otherwise its loss is said with its size.
    void takeHandover() {
        auto& carry = r.handover_.carry;
        if(carry.empty()) { return; }
        // the same boot, and its rings read on where the session before stopped (not skipped: DirectRtt::skipUnread)
        bool const  sameBoot = rtt->sessionEpoch() && r.handover_.carryEpoch
                            && *rtt->sessionEpoch() == *r.handover_.carryEpoch
                            && !rtt->staleSkipped();
        std::size_t dropped  = 0;
        for(auto const& [upIndex, open] : carry) {
            auto const ch = std::ranges::find(channels, upIndex, &LogChannel::upIndex);
            if(sameBoot && ch != channels.end()) {
                ch->rtt.resume(open);
            } else {
                dropped += open.bytes.size();
            }
        }
        if(dropped != 0) {
            r.say(
              fmt::format("{} byte{} of an unfinished line dropped: the session before ended {}{}",
                          dropped,
                          dropped == 1 ? "" : "s",
                          r.handover_.carryCause,
                          rtt->sessionEpoch() ? " and the target booted again since"
                                              : " (no RTT epoch to tell whether the target booted "
                                                "since)"));
        }
        carry.clear();
        r.handover_.carryEpoch.reset();
    }

    // A ring that was full as this session opened it, of an image whose records a full ring cuts: what is cut at its
    // end is said as that, once, and not as damage.
    void expectCuts() {
        for(auto& ch : channels) {
            auto const size = ch.upIndex < r.fullRings_.size() ? r.fullRings_[ch.upIndex] : 0U;
            if(size == 0 || !rtt->beginsAtReadOffset(ch.upIndex)) { continue; }
            ch.rtt.cutsAtFullRing(size);
            ch.rtt.onCut = [&reader = r, upIndex = ch.upIndex](std::size_t bytes) {
                reader.say(fmt::format(
                  "channel {}: the target's ring was full when this session began - {} byte{} of "
                  "records the target cut at its end left out; lines behind them are lost in the "
                  "target, and this image does not count them (LossPolicy::Silent)",
                  upIndex,
                  bytes,
                  bytes == 1 ? "" : "s"));
            };
        }
    }

    void allocateChunks() {
        upChunks.resize(static_cast<std::size_t>(std::max(started.numUpBuffers, 0)));
        passOuts.resize(upChunks.size());
        logOuts.resize(upChunks.size());
        for(auto const& ch : channels) {
            if(ch.upIndex >= upChunks.size()) { continue; }
            upChunks[ch.upIndex].resize(
              std::max<std::size_t>(rttBufferChunkSize, rtt->upSize(ch.upIndex)));
            passOuts[ch.upIndex] = logOuts[ch.upIndex] = std::span{upChunks[ch.upIndex]};
        }
        for(auto const& dc : channelMap.duplexChannels) {
            if(!dc.upIndex || *dc.upIndex >= upChunks.size() || !r.duplexBridge.sendToClient) {
                continue;
            }
            upChunks[*dc.upIndex].resize(duplexChunkSize);
            passOuts[*dc.upIndex] = std::span{upChunks[*dc.upIndex]};
        }
    }
};

template<typename TransportT>
BasicRttReader<TransportT>::BasicRttReader(uc_log::printer::ReaderConnection connection,
                                           uc_log::printer::ReaderSink       sink,
                                           uc_log::printer::ImageSource      image,
                                           uc_log::printer::ReaderOptions    options,
                                           uc_log::printer::DuplexBridge     duplexBridge_)
  : host{std::move(connection.host)}
  , device{std::move(connection.device)}
  , speed{connection.speed}
  , probe{std::move(connection.probe)}
  , scriptFile{std::move(connection.scriptFile)}
  , debugKeyFile{std::move(connection.debugKeyFile)}
  , kvasirOnUsb{connection.kvasirOnUsb}
  , sink_{std::move(sink)}
  , imageSource{std::move(image)}
  , readerOptions{std::move(options)}
  , duplexBridge{std::move(duplexBridge_)}
  , health_{[this](std::string_view m) { sayError(m); },
            [this](std::string_view m) { sayTool(m); },
            readerOptions.park,
            readerOptions.stall,
            readerOptions.stallFirstStep,
            readerOptions.leaveStuck}
  , parts_{std::make_unique<uc_log::printer::reader::Parts<TransportT>>(
      sink_.messages,
      sink_,
      imageSource,
      readerOptions,
      [this](TransportT& jlink) { return healthBeforeFlashWait(jlink); })}
  , thread{[this](std::stop_token const& stoken) {
      parts_->ops.resetType = readerOptions.resetType;
      run(stoken);
  }} {
    static_assert(busyHaltPoll + std::chrono::milliseconds{30}
                  < uc_log::printer::RttChannel::frameTimeout);
}

// out of line: Parts is complete only here
template<typename TransportT>
BasicRttReader<TransportT>::~BasicRttReader() = default;

template<typename TransportT>
auto BasicRttReader<TransportT>::leave() -> void {
    if(!thread.joinable()) { return; }
    thread.request_stop();
    thread.join();
    // (who waits for one is told; the window's own nobody waits for)
    bool const flash = flashFlag.exchange(false);
    bool const reset = targetResetFlag.exchange(false);
    if(flash || reset) { sayToolError(droppedMessage); }
    if constexpr(requires { pumpResume_.closed; }) {
        if(pumpResume_.token != 0 && (!pumpResume_.closed || pumpResume_.paused)) {
            sayToolError(
              fmt::format("the connection to the {} was not up at the end: log lines it read for "
                          "this printer since are not taken",
                          TransportT::toolName));
        }
    }
    // the reader thread's from here on: what it kept of the probe's stream is this one's
    closePlace(nullptr, std::stop_token{});
    forgetPlace();
}

template<typename TransportT>
auto BasicRttReader<TransportT>::say(std::string_view text) const -> void {
    sink_.messages.status(text);
}

template<typename TransportT>
auto BasicRttReader<TransportT>::sayError(std::string_view text) const -> void {
    sink_.messages.error(text);
}

template<typename TransportT>
auto BasicRttReader<TransportT>::sayTool(std::string_view text) const -> void {
    sink_.messages.tool(text);
}

template<typename TransportT>
auto BasicRttReader<TransportT>::sayToolError(std::string_view text) const -> void {
    sink_.messages.toolError(text);
}

template<typename TransportT>
auto BasicRttReader<TransportT>::sayLanded(uc_log::printer::LandedReadOffset const& landed) const
  -> void {
    // A loss needs the whole ring logged inside the window (LandedReadOffset::bytesForALoss): said as the rate that
    // takes, to be held against what the target logs.
    auto const us = std::max<std::int64_t>(landed.window.count(), 1);
    sayTool(fmt::format(
      "channel {}: a read offset written as the target booted landed in its new block (offset {}, "
      "the new boot's write offset {}, ring {} bytes); put back to 0 after {} us - lost only if "
      "the "
      "target logged {} bytes in that time ({:.1f} MB/s)",
      landed.ring,
      landed.staleOffset,
      landed.writeOffset,
      landed.size,
      us,
      landed.bytesForALoss(),
      static_cast<double>(landed.bytesForALoss()) / static_cast<double>(us)));
}

template<typename TransportT>
auto BasicRttReader<TransportT>::controlBlockPresent(TransportT&   jlink,
                                                     std::uint32_t address) -> bool {
    std::array<std::byte, uc_log::printer::rtt_block::id.size()> raw{};
    try {
        jlink.readMemory(address, raw);
    } catch(std::exception const&) { return false; }
    return uc_log::printer::rtt_block::View{raw}.hasId();
}

template<typename TransportT>
auto BasicRttReader<TransportT>::checkTargetAnswers(TransportT&        jlink,
                                                    Clock::time_point& lastAnswer) -> void {
    if(uc_log::printer::tryReadWord(jlink, uc_log::printer::cortex_m::cpuid)) {
        lastAnswer = Clock::now();
        return;
    }
    if(Clock::now() - lastAnswer > targetSilentLimit) {
        throw TargetSilent{
          fmt::format("no answer from the target for {} s",
                      std::chrono::duration_cast<std::chrono::seconds>(targetSilentLimit).count())};
    }
}

template<typename TransportT>
auto BasicRttReader<TransportT>::awaitTargetAnswers(TransportT&            jlink,
                                                    std::stop_token const& stoken) -> void {
    auto lastAnswer = Clock::now();
    while(!stoken.stop_requested()
          && !uc_log::printer::tryReadWord(jlink, uc_log::printer::cortex_m::cpuid))
    {
        checkTargetAnswers(jlink, lastAnswer);
        Clock::sleep_for(std::chrono::milliseconds{50});
    }
}

template<typename TransportT>
auto BasicRttReader<TransportT>::awaitControlBlockAfterReset(TransportT&            jlink,
                                                             std::stop_token const& stoken)
  -> void {
    if(!handover_.awaitBlock) { return; }
    handover_.awaitBlock = false;
    auto endedEpoch      = std::exchange(handover_.endedEpoch, std::nullopt);
    auto epochAt         = rttEpochAddress();
    uc_log::printer::reader::EndedBoot ended;
    auto const                         newBoot = [&](std::uint32_t at) {
        if(!controlBlockPresent(jlink, at)) { return false; }
        if(!endedEpoch || !epochAt) { return true; }
        auto const epoch = uc_log::printer::tryReadWord(jlink, *epochAt);
        if(!epoch) { return false; }
        if(*epoch != *endedEpoch) { return true; }
        auto const block = imageSource.block();
        if(block.address != at
           || !ended.runs(jlink,
                          block,
                          *epochAt,
                          *epoch,
                          imageSource.vectorTables ? imageSource.vectorTables() : std::nullopt))
        {
            return false;
        }
        say(
          fmt::format("the image runs on in the boot the log is in (RTT epoch {}): the reset seen "
                      "was the one in front of it, no other boot is waited for",
                      *epoch));
        return true;
    };
    auto address = imageSource.block().address;
    if(address == 0) { return; }
    bool       told            = false;
    auto const waitStart       = Clock::now();
    auto       nextHealthCheck = waitStart + healthCheckPeriod;
    auto       lastAnswer      = waitStart;
    health_.beginWait();
    uc_log::printer::reader::HeldCore       held;
    uc_log::printer::DirectMemoryRead const readsRam
      = [&jlink](std::uint32_t at, std::span<std::byte> out) {
            try {
                jlink.readMemory(at, out);
            } catch(std::exception const&) { return false; }
            return true;
        };
    while(!stoken.stop_requested() && !targetResetFlag && !flashFlag && !jlinkResetFlag
          && !newBoot(address))
    {
        checkTargetAnswers(jlink, lastAnswer);
        if(!told) {
            say(
              fmt::format("waiting for the RTT control block at {:#010x}: the "
                          "target runs something else (its boot ROM?)",
                          address));
            told = true;
        }
        if(held.found(jlink)) {
            say(
              fmt::format("waiting for the RTT control block at {:#010x}: the target does not come "
                          "out of a reset, its core is held in it",
                          address));
        }
        // the build's files may change meanwhile (a rebuild, or back to what the target runs), or another image is on
        // the target: the block is where the map says now - waiting on at the old map's address waited for good
        bool const follows = imageSource.stillWaiting && imageSource.stillWaiting(readsRam);
        bool const due     = Clock::now() > nextHealthCheck;
        if(due) {
            nextHealthCheck = Clock::now() + healthCheckPeriod;
            auto const action
              = health_.checkWhileWaiting(jlink, waitStart, parts_->ops.haltRequested);
            if(action == Health::Action::printerReset) {
                askAgain(targetResetFlag);
                break;
            }
            if(action == Health::Action::recovered || action == Health::Action::resetLine) {
                // the recovery reset the chip: the DLL's connection may not see the target again until it connects
                // anew, and a connect right away can land in the new boot's boot ROM window - off the probe a moment
                // first; the next connection waits for the new boot's block
                handover_.awaitBlock = true;
                afterRecovery(action);
                throw std::runtime_error{"the target was recovered: connecting again to see it"};
            }
        }
        if(follows || due) {
            if(auto const now = rttEpochAddress(); now != epochAt) {
                // the ended boot's epoch stands elsewhere: it is not one the next boot moves
                epochAt = now;
                endedEpoch.reset();
            }
            if(auto const now = imageSource.block().address; now != address) {
                if(now == 0) { break; }
                address = now;
                told    = false;
            }
        }
        parts_->ops.serve(jlink);
        Clock::sleep_for(controlBlockPoll);
    }
}

template<typename TransportT>
auto BasicRttReader<TransportT>::serviceProbeListRequest() -> void {
    if(!probeListRequest.exchange(false)) { return; }
    ProbeList list;
    try {
        auto& found = list.probes;
        for(auto const& p : TransportT::listProbes()) {
            Probe listed{p.serialNumber, p.product, p.nickName, p.onUsb};
            // only a transport that finds Kvasir probes says which are; a J-Link's list holds none
            if constexpr(requires { p.kvasir; }) { listed.kvasir = p.kvasir; }
            found.push_back(std::move(listed));
        }
        sayTool(fmt::format("found {} {}{}",
                            found.size(),
                            TransportT::toolName,
                            found.size() == 1 ? "" : "s"));
    } catch(std::exception const& e) {
        auto why = fmt::format("listing the {}s failed: {}", TransportT::toolName, e.what());
        sayToolError(why);
        list = {.probes = {}, .notes = {std::move(why)}};
    }
    {
        std::scoped_lock<std::mutex> lock{probesMutex};
        probes_ = std::move(list);
    }
    probesVersion_.fetch_add(1, std::memory_order_release);
}

template<typename TransportT>
auto BasicRttReader<TransportT>::openRttSource(TransportT&                          jlink,
                                               uc_log::printer::RttBlockInfo const& blockInfo,
                                               std::optional<std::uint32_t>         announceBlock)
  -> std::unique_ptr<uc_log::printer::RttSource<TransportT>> {
    // in front of the open: behind it the rings are read already
    fullRings_ = !blockInfo.none && blockInfo.address != 0 && imageSource.cutsRecords
                  && imageSource.cutsRecords()
                 ? uc_log::printer::reader::fullRings(jlink, blockInfo)
                 : std::vector<std::uint32_t>{};
    if(blockInfo.none) {
        sayTool(
          "the image has no RTT control block (its map names none): no log, target requests only");
        return std::make_unique<uc_log::printer::NoRtt<TransportT>>();
    }
    auto const sayStaleSkipped = [this](std::uint32_t epoch, std::uint32_t skipped) {
        say(fmt::format(
          "the RTT epoch stays odd ({:#x}): a boot that died in its init - {} byte{} in "
          "the rings skipped unread (they may be the ended boot's tail; never read from "
          "the middle of a record)",
          epoch,
          skipped,
          skipped == 1 ? "" : "s"));
    };
    // a transport whose probe reads the rings itself (a Kvasir debug probe's pump): that, unless the printer is to
    // read them through it
    if constexpr(requires { &TransportT::openPump; }) {
        if(!readerOptions.rttViaPrinter) {
            auto pump = jlink.openPump(
              blockInfo.address,
              blockInfo.totalBuffers,
              rttEpochAddress(),
              announceBlock,
              nameRead(jlink),
              [this](std::string_view m) { say(m); },
              [this](std::string_view m) { sayError(m); },
              pumpResume_);
            if(!pump) {
                // the next connection waits until a block is at the map's address
                handover_.awaitBlock = true;
                throw std::runtime_error{
                  fmt::format("no RTT control block the probe can read at {:#010x}",
                              blockInfo.address)};
            }
            sayTool(fmt::format("RTT read by the probe at {:#010x}", blockInfo.address));
            // the unfinished heads of records the printer before left in its place's file: in front of the first
            // bytes of their rings (takeHandover: only where the boot is the same)
            if(!pumpResume_.carry.empty()) {
                for(std::size_t i = 0; i != pumpResume_.carry.size(); ++i) {
                    if(!pumpResume_.carry[i].nothing()) {
                        handover_.carry[static_cast<std::uint32_t>(i)]
                          = std::move(pumpResume_.carry[i]);
                    }
                }
                if(!handover_.carry.empty()) {
                    handover_.carryEpoch
                      = pumpResume_.fenced ? std::optional{pumpResume_.epoch} : std::nullopt;
                    handover_.carryCause = "in the printer before this one";
                }
                pumpResume_.carry.clear();
            }
            if(auto const skipped = pump->staleSkipped()) {
                sayStaleSkipped(pump->sessionEpoch().value_or(0), *skipped);
            }
            return pump;
        }
    }
    // a transport with no RTT a host polls (a Kvasir probe) has no DLL to fall back to
    static constexpr bool transportHasRtt
      = requires(TransportT& t) { t.startRtt(std::uint32_t{}, std::uint32_t{}); };
    if(readerOptions.directRtt || !transportHasRtt) {
        if(auto direct = uc_log::printer::DirectRtt<TransportT>::open(jlink,
                                                                      blockInfo.address,
                                                                      blockInfo.totalBuffers,
                                                                      rttEpochAddress()))
        {
            sayTool(fmt::format("RTT read by the printer at {:#010x}", blockInfo.address));
            if(auto const skipped = direct->staleSkipped()) {
                sayStaleSkipped(direct->sessionEpoch(), *skipped);
            }
            return std::make_unique<uc_log::printer::DirectSource<TransportT>>(jlink,
                                                                               std::move(*direct),
                                                                               nameRead(jlink));
        }
    }
    if constexpr(transportHasRtt) {
        sayTool("RTT read by the J-Link DLL");
        return std::make_unique<uc_log::printer::DllRtt<TransportT>>(
          jlink,
          blockInfo.address,
          blockInfo.totalBuffers,
          [this](std::string_view m) { sayError(m); });
    } else {
        // nothing else can find the block: the next connection waits until one is at the map's address
        handover_.awaitBlock = true;
        throw std::runtime_error{
          fmt::format("no RTT control block the printer can read at {:#010x}", blockInfo.address)};
    }
}

// The names lie in the image's flash, and they are asked for as a session begins: the firmware is in its start-up, where
// it may write its own flash. The gate's look at the flash interface does not help there - the firmware takes the
// interface between the look and the read, and on an RP2350 a memory-mapped read under way at that moment never ends:
// the interface stays busy and the core waits on it until a watchdog reset.
template<typename TransportT>
auto BasicRttReader<TransportT>::nameRead(TransportT& jlink) const
  -> uc_log::printer::DirectMemoryRead {
    return
      [this, target = parts_->gate.read(jlink)](std::uint32_t address, std::span<std::byte> out) {
          if(imageSource.constants) {
              if(auto const bytes = imageSource.constants(address, out.size())) {
                  auto const rest
                    = std::ranges::copy(*bytes | std::views::take(out.size()), out.begin()).out;
                  std::ranges::fill(rest, out.end(), std::byte{});
                  return true;
              }
          }
          return target(address, out);
      };
}

template<typename TransportT>
auto BasicRttReader<TransportT>::rttEpochAddress() const -> std::optional<std::uint32_t> {
    return imageSource.rttEpoch ? imageSource.rttEpoch() : std::nullopt;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::liveEpoch(TransportT& jlink) const
  -> std::optional<std::uint32_t> {
    auto const at = rttEpochAddress();
    return at ? uc_log::printer::tryReadWord(jlink, *at) : std::nullopt;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::frameCheckOfImage() const -> remote_fmt::FrameCheck {
    return imageSource.frameCheck ? imageSource.frameCheck() : remote_fmt::FrameCheck::either;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::decodeAllowed(TransportT&                        jlink,
                                               uc_log::printer::LeaveCheck const& leave) -> bool {
    if(!imageSource.decodeGate) { return true; }
    return imageSource.decodeGate(parts_->gate.read(jlink, leave), leave);
}

template<typename TransportT>
auto BasicRttReader<TransportT>::replacePending(std::stop_token const& stoken) const -> bool {
    return stoken.stop_requested() || jlinkResetFlag || targetResetFlag || flashFlag;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::pauseBeforeReconnect(std::stop_token const& stoken) -> void {
    auto const end = Clock::now() + reconnectPause;
    while(!stoken.stop_requested() && Clock::now() < end) {
        unsigned const asked = flashesAsked_;
        if(std::exchange(flashesSeen_, asked) != asked) { return; }
        Clock::sleep_for(reconnectPoll);
    }
}

template<typename TransportT>
auto BasicRttReader<TransportT>::healthBeforeFlashWait(TransportT& jlink) -> bool {
    auto const action = health_.checkWhileWaiting(jlink, Clock::now(), parts_->ops.haltRequested);
    if(action == Health::Action::printerReset) {
        askAgain(targetResetFlag);
        return true;
    }
    if(action != Health::Action::none) {
        afterRecovery(action);
        return true;
    }
    return false;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::writeAll() const -> std::optional<uc_log::printer::WrittenLog> {
    return sink_.writeAll ? sink_.writeAll() : uc_log::printer::WrittenLog{};
}

template<typename TransportT>
auto BasicRttReader<TransportT>::replayKilled() -> void {
    if constexpr(requires { TransportT::replayKilled(pumpResume_, uc_log::printer::KilledLog{}); })
    {
        try {
            TransportT::replayKilled(
              pumpResume_,
              uc_log::printer::KilledLog{
                .entry    = sink_.entry,
                .writeAll = [this] { return writeAll(); },
                .strings  = [this](std::filesystem::path const& file)
                  -> std::optional<uc_log::printer::LogStrings> {
                    auto strings
                      = imageSource.catalogAt ? imageSource.catalogAt(file) : std::nullopt;
                    if(!strings) { return std::nullopt; }
                    return uc_log::printer::LogStrings{.strings    = std::move(*strings),
                                                       .frameCheck = frameCheckOfImage()};
                },
                .wrong =
                  [this](std::string_view m, remote_fmt::ParseError kind) {
                      if(kind == remote_fmt::ParseError::format) {
                          sink_.messages.formatError(m);
                      } else {
                          sayError(m);
                      }
                  },
                .bootRead =
                  [this](uc_log::printer::BootLedger::ReadBoot const& before,
                         std::uint32_t                                epoch,
                         uc_log::printer::SessionBoots const&         boots) {
                      parts_->boots.replayed(before, epoch, boots);
                  },
                .say      = [this](std::string_view m) { say(m); },
                .sayError = [this](std::string_view m) { sayError(m); }});
        } catch(std::exception const& e) {
            sayError(fmt::format("⚠ what a killed printer left is not read: {}", e.what()));
        }
    }
}

template<typename TransportT>
auto BasicRttReader<TransportT>::countOnFromBefore(TransportT& jlink) -> void {
    if constexpr(requires { jlink.readBefore(pumpResume_); }) {
        if(std::exchange(countsOn_, true)) { return; }
        if(auto const before = jlink.readBefore(pumpResume_)) {
            parts_->boots.goesOnBehind(*before);
        }
    } else {
        static_cast<void>(jlink);
    }
}

template<typename TransportT>
auto BasicRttReader<TransportT>::takeOtherImage(TransportT&            jlink,
                                                std::stop_token const& stoken) -> bool {
    if constexpr(requires { TransportT::otherImage(pumpResume_, std::string_view{}); }) {
        if(!imageSource.catalogText) { return false; }
        auto const other = TransportT::otherImage(pumpResume_, imageSource.catalogText());
        if(!other) { return false; }
        OtherLog log{};
        auto     strings = other->strings && imageSource.catalogAt
                           ? imageSource.catalogAt(*other->strings)
                           : std::nullopt;
        if(strings) {
            log.logRings   = other->logRings;
            log.frameCheck = frameCheckOfImage();
            say(
              "the target was flashed with another image since the printer before this one: what "
              "the "
              "probe read of the one before comes first, with that image's strings");
        } else {
            sayError(
              "⚠ the target was flashed with another image since the printer before this one, and "
              "there is no copy of that image's strings: what the probe read of its log is left "
              "out");
        }
        Session s{*this,
                  jlink,
                  strings ? std::move(*strings) : std::unordered_map<std::uint16_t, std::string>{},
                  std::nullopt,
                  stoken,
                  log};
        static_cast<void>(endSession(s, SessionEnd::stopOrReplace, stoken));
        return true;
    } else {
        static_cast<void>(jlink);
        static_cast<void>(stoken);
        return false;
    }
}

template<typename TransportT>
auto BasicRttReader<TransportT>::run(std::stop_token const& stoken) -> void {
    replayKilled();
    while(!stoken.stop_requested()) {
        sayTool(fmt::format("start {}", TransportT::toolName));
        std::optional<std::chrono::milliseconds>
          announcedPause;   // the session ended for an announced reset
        try {
            takePendingConnection();
            TransportT jlink{device,
                             speed,
                             connection(stoken),
                             [this](std::string_view m) { sayTool(m); },
                             [this](std::string_view m) { sayToolError(m); }};
            // another connection asked for while this one was made: nothing of what is asked since is this probe's
            if(connectionPending()) { continue; }
            noteProbe(jlink);
            takeFreeings();
            countOnFromBefore(jlink);
            // the printer's own flash or reset comes first on this connection: a place a probe keeps for it since an
            // announced reset's pause is not read for meanwhile
            bool const replaces = flashFlag.load() || targetResetFlag.load();
            if(replaces) { closePlace(&jlink, stoken); }
            bool const resetLine
              = std::exchange(resetPinOnce_, false);   // this connection's reset: the line
            jlink.setResetType(resetLine ? resetTypeLine
                                         : parts_->ops.resetType.load(std::memory_order_relaxed));
            resetByLine_
              = resetLine || parts_->ops.resetType.load(std::memory_order_relaxed) == resetTypeLine;
            jlink.setPreResetCommands(readerOptions.preResetCommands);
            if(!resetLine) {
                awaitTargetAnswers(jlink, stoken);
                // what the probe read for that place behind the pause is taken first: logged in front of the flash
                // or reset, its boot a read one
                if(replaces && placePaused()) { takePaused(jlink, stoken); }
            }   // the reset line is tried on a silent one
            if(serviceFlashAndReset(jlink)) { continue; }
            awaitControlBlockAfterReset(jlink, stoken);
            // in front of the look: a reset the flag tells of behind it moves this epoch
            toldResets_.connected(liveEpoch(jlink));
            // our own reset (or flash) set it: only a reset after this point is from outside
            (void)parts_->gate.resetSinceLastLook(jlink);
            announcedPause = runSession(jlink, stoken);
        } catch(TargetSilent const& e) {
            escalateSilentTarget(e.what());
            pauseBeforeReconnect(stoken);
        } catch(std::exception const& e) {
            sayToolError(fmt::format("caught {}", e.what()));
            pauseBeforeReconnect(stoken);
        } catch(...) {
            // a non-std exception (e.g. from a callback) must reconnect, not terminate
            sayToolError("caught unknown exception");
            pauseBeforeReconnect(stoken);
        }
        takeFreeings();   // a connection that failed in its attach (a stuck target) had its Welcome
        Status notRunning{};
        notRunning.isRunning = 0;
        status               = notRunning;
        parts_->ops.halted = false;   // haltRequested stays: a core a client halted is still halted
        parts_->ops.failAll("the target is not connected");
        sayTool(fmt::format("stopped {}", TransportT::toolName));
        if(announcedPause) {
            pauseForAnnouncedReset(stoken, *announcedPause);
            // stopped in it: not back after it - a probe that reads RTT itself is told so
            if(stoken.stop_requested()) { closePlace(nullptr, stoken); }
        }
        if(std::exchange(offProbeOnce_, false)) {
            sayTool(
              fmt::format("off the probe {} ms after the recovery: the new boot runs its boot "
                          "ROM untouched",
                          recoveryOffProbe.count()));
            Clock::sleep_for(recoveryOffProbe);
        }
    }
}

template<typename TransportT>
auto BasicRttReader<TransportT>::afterRecovery(typename Health::Action action) -> void {
    if(action == Health::Action::resetLine) {
        resetPinOnce_ = true;
        askAgain(targetResetFlag);
        return;
    }
    if(action == Health::Action::recovered) { offProbeOnce_ = true; }
}

template<typename TransportT>
auto BasicRttReader<TransportT>::escalateSilentTarget(std::string_view what) -> void {
    handover_.awaitBlock
      = true;   // the next connection waits (and watches the silence) before a session
    auto const n = ++silentConnections_;
    if(readerOptions.leaveStuck) {
        sayError(fmt::format("{}: left as it is (--leave_stuck) - the printer keeps trying", what));
    } else if(n < silentResetAfter) {
        sayError(fmt::format("{}: the probe connects again ({} of {} before a reset)",
                             what,
                             n,
                             silentResetAfter - 1));
    } else if(n == silentResetAfter) {
        sayError(fmt::format("{} after {} new connections: resetting it through its reset line",
                             what,
                             n - 1));
        resetPinOnce_ = true;
        askAgain(targetResetFlag);
    } else {
        sayError(
          fmt::format("{} after a reset through its reset line: power-cycle it (unplug its USB) - "
                      "the printer keeps trying",
                      what));
    }
}

template<typename TransportT>
auto BasicRttReader<TransportT>::takePendingConnection() -> void {
    // first: a connection asked for behind the look below sets it again, and ends the one made now
    jlinkResetFlag = false;
    bool dropped   = false;
    {
        std::scoped_lock<std::mutex> lock{connectionMutex};
        if(pendingConnection) {
            // the other probe has a history of its own
            flashAttempt         = 0;
            silentConnections_   = 0;
            resetPinOnce_        = false;
            offProbeOnce_        = false;
            dropped              = std::exchange(requestDropped_, false);
            bool const atAddress = pendingConnection->by == uc_log::printer::ConnectBy::address;
            host                 = atAddress ? std::move(pendingConnection->host) : std::string{};
            probe                = atAddress ? std::string{} : std::move(pendingConnection->probe);
            kvasirOnUsb          = pendingConnection->by == uc_log::printer::ConnectBy::usb;
            pendingConnection.reset();
        }
    }
    if(dropped) { sayToolError(droppedMessage); }
    if(readerOptions.beforeConnect) { readerOptions.beforeConnect(); }
    serviceProbeListRequest();
}

template<typename TransportT>
auto BasicRttReader<TransportT>::connectionPending() const -> bool {
    std::scoped_lock<std::mutex> const lock{connectionMutex};
    return pendingConnection.has_value();
}

template<typename TransportT>
auto BasicRttReader<TransportT>::askAgain(std::atomic<bool>& request) -> void {
    std::scoped_lock<std::mutex> const lock{connectionMutex};
    if(!pendingConnection) { request = true; }
}

template<typename TransportT>
auto BasicRttReader<TransportT>::take(std::atomic<bool>& request) -> bool {
    std::scoped_lock<std::mutex> const lock{connectionMutex};
    return !pendingConnection && request.exchange(false);
}

template<typename TransportT>
auto BasicRttReader<TransportT>::noteProbe(TransportT& jlink) -> void {
    uc_log::printer::ProbeInUse now{};
    if constexpr(requires { jlink.inUse(); }) {
        now = jlink.inUse();
    } else {
        if constexpr(requires { jlink.serialNumber(); }) { now.serial = jlink.serialNumber(); }
        using uc_log::printer::ProbeWay;
        if(!host.empty()) {
            now.way = ProbeWay::network;
        } else if(probe.empty()) {
            now.way = ProbeWay::usb;
        }
    }
    std::scoped_lock<std::mutex, std::mutex> const lock{connectionMutex, probeInUseMutex_};
    if(!pendingConnection) { probeInUse_ = std::move(now); }
}

template<typename TransportT>
auto BasicRttReader<TransportT>::connection(std::stop_token const& stoken) ->
  typename TransportT::Connection {
    // the port: the transport's own
    typename TransportT::Connection c{.host = host, .probe = probe, .scriptFile = scriptFile};
    // a transport whose requests wait for others (a probe another client flashes) stops waiting with this
    if constexpr(requires { c.stop = stoken; }) { c.stop = stoken; }
    // a debug key file only for a transport that enters a key itself (the probe's); a J-Link's script does
    if constexpr(requires { c.debugKeyFile; }) { c.debugKeyFile = debugKeyFile; }
    // on USB only for a transport that has USB of its own kind (the probe's); a J-Link on USB has no host
    if constexpr(requires { c.onUsb; }) { c.onUsb = kvasirOnUsb; }
    // what the probe did by itself to a stuck target, and whether it may: for a transport whose probe does that
    if constexpr(requires { c.freeings = &freeings_; }) { c.freeings = &freeings_; }
    if constexpr(requires { c.leaveStuck; }) { c.leaveStuck = readerOptions.leaveStuck; }
    return c;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::closePlace(TransportT*            jlink,
                                            std::stop_token const& stoken) -> void {
    if constexpr(requires { TransportT::closePlace(connection(stoken), pumpResume_); }) {
        try {
            if(jlink != nullptr) {
                jlink->closePlace(pumpResume_);
            } else {
                TransportT::closePlace(connection(stoken), pumpResume_);
            }
        } catch(std::exception const& e) {
            sayToolError(
              fmt::format("closing this printer's place in the probe's stream: {}", e.what()));
        }
    } else {
        static_cast<void>(jlink);
        static_cast<void>(stoken);
    }
}

template<typename TransportT>
auto BasicRttReader<TransportT>::placePaused() const -> bool {
    if constexpr(requires { TransportT::placePaused(pumpResume_); }) {
        return TransportT::placePaused(pumpResume_);
    } else {
        return false;
    }
}

template<typename TransportT>
auto BasicRttReader<TransportT>::takePaused(TransportT&            jlink,
                                            std::stop_token const& stoken) -> void {
    try {
        // the flash or reset that waits is the reason to be here: only the stop ends this check early
        bool                              left    = false;
        uc_log::printer::LeaveCheck const stopped = [&left, &stoken] {
            left = left || stoken.stop_requested();
            return left;
        };
        runSessionStart(jlink, stopped);
        bool const allowed = !left && decodeAllowed(jlink, stopped);
        if(left) { return; }   // whose log it is stays unknown
        if(!allowed) {
            // that image's log, never decoded with the build's strings - nor handed to the next session behind the
            // printer's flash or reset, whose target may run the build's image by then
            forgetPlace();
            sayTool(
              "what the probe read behind the announced reset is dropped: the target ran another "
              "image than the build's files");
            return;
        }
        Session s{*this, jlink, imageSource.catalog(), std::nullopt, stoken};
        parts_->boots.sessionStart(jlink, s.rtt->sessionEpoch(), s.rtt->sessionBoots());
        static_cast<void>(endSession(s, SessionEnd::stopOrReplace, stoken));
        s.settleUnprinted();
    } catch(std::exception const& e) {
        sayTool(fmt::format("what the probe read behind the announced reset is not taken first: {}",
                            e.what()));
    }
}

template<typename TransportT>
auto BasicRttReader<TransportT>::forgetPlace() -> void {
    if constexpr(requires { TransportT::forgetPlace(pumpResume_); }) {
        // the lines of it are written first: with the place its journal goes
        static_cast<void>(writeAll());
        TransportT::forgetPlace(pumpResume_);
    }
}

template<typename TransportT>
auto BasicRttReader<TransportT>::bootReplaced() -> void {
    if constexpr(requires { TransportT::bootReplaced(pumpResume_); }) {
        TransportT::bootReplaced(pumpResume_);
    }
}

template<typename TransportT>
auto BasicRttReader<TransportT>::takeFreeings() -> void {
    if constexpr(requires { freeings_.take(); }) {
        for(auto& news : freeings_.take()) {
            if(news.error) {
                sayError(news.text);
            } else {
                say(news.text);
            }
            if(news.cause) { parts_->boots.resetBy(std::move(*news.cause)); }
        }
    }
}

template<typename TransportT>
auto BasicRttReader<TransportT>::serviceFlashAndReset(TransportT& jlink) -> bool {
    if(flashFlag.load() || targetResetFlag.load()) { parts_->boots.beforeReplacing(jlink); }
    bool restart = false;
    bool started
      = false;   // the reset behind a download belongs to it, whatever is asked meanwhile
    if(take(flashFlag)) {
        flashesSeen_ = flashesAsked_;
        restart      = flashTarget(jlink);
        started      = !isRamImage();
    }
    if(take(targetResetFlag) || started) { restart = resetTargetNow(jlink) || restart; }
    return restart;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::flashTarget(TransportT& jlink) -> bool {
    flashing_           = true;
    auto const ramImage = ramImageStart();
    try {
        if(ramImage) {
            // no reset after the download: it would boot flash, not the image
            if(!*ramImage) { throw std::runtime_error{ramImage->error()}; }
            sayTool("flashing RAM image");
            jlink.flashRamImage(imageSource.hexFile(), **ramImage);
            sayTool("flashing RAM image succeeded, started it");
        } else {
            sayTool("resetting target");
            jlink.resetTarget();
            sayTool("resetting target succeeded");
            sayTool("flashing target");
            jlink.flash(imageSource.hexFile());
            sayTool("flashing target succeeded");
        }
    } catch(std::exception const& e) {
        flashing_ = false;
        // a target whose flash interface is stalled (an RP2350 QMI left busy by its boot ROM) fails every download
        // ("RAMCode did not respond") until the package's recovery has run: run it and download again, not
        // counted as an attempt
        if(!ramImage && health_.recoverStalledFlash(jlink, e.what())) {
            askAgain(flashFlag);
            throw;
        }
        // a J-Link with a second client fails about every other download; a flash interface stuck where no
        // register shows it fails every one until the chip has booted once more (prepareRetry)
        if(++flashAttempt >= flashAttempts) {
            flashAttempt = 0;
            setOutcome(flashOutcome_, std::string{e.what()}, sessionCount());
        } else {
            if(!ramImage) { prepareRetry(jlink, e.what()); }
            askAgain(flashFlag);
        }
        throw;
    }
    flashAttempt = 0;
    if(imageSource.downloaded) { imageSource.downloaded(); }
    health_.flashDone();
    parts_->boots.restartAfterDownload();
    // what a probe kept for this printer is no log of the image downloaded now: an ended boot's at best, another
    // image's (one that ran while this printer held at the gate, or that another printer read) at worst - it came
    // decoded with this build's strings, its boot words went to the ledger and its sessions' end was said as "the
    // target booted again", behind which the reader waited for an epoch the running boot never gets. The probe's
    // place is closed for good first: the one closed at this connection's start was opened again where what the
    // probe read behind an announced reset's pause was taken (takePaused) and closed as a kept one - away and not
    // closed for good, it held the stream ring against the flashed boot's new place for resumeGrace
    closePlace(&jlink, std::stop_token{});
    forgetPlace();
    flashing_                 = false;
    parts_->ops.haltRequested = false;   // the image starts anew
    setOutcome(flashOutcome_, std::string{}, sessionCount());
    return true;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::prepareRetry(TransportT&      jlink,
                                              std::string_view why) -> void {
    health_.recoverBeforeRetry(jlink, why);
    try {
        jlink.resetTarget();
        jlink.go();
        Clock::sleep_for(retryBootTime);
    } catch(std::exception const& e) {
        sayToolError(
          fmt::format("the reset before the next download attempt failed: {}", e.what()));
    }
}

template<typename TransportT>
auto BasicRttReader<TransportT>::resetTargetNow(TransportT& jlink) -> bool {
    // every resetAndWait() numbered up to here is served by this reset
    auto const  covered  = resetRequests_.load();
    auto const  ramImage = ramImageStart();
    std::string error;
    bool        reset = false;
    if(ramImage && !*ramImage) {
        // nothing to start: told, not retried (the files will not change)
        error = ramImage->error();
        sayToolError(fmt::format("not reset: {}", error));
    } else {
        // a reset asked for through the reset pin (resetAndWait's `line`): one pulse on the pin (JLink::
        // pulseResetPin: J-Link reset type 2 pulses an RP2350's RUN three times); a RAM image is loaded again
        // with reset type 2 for this one, then the configured type again
        bool const line = resetLineRequested_.exchange(false);
        sayTool(
          ramImage
            ? fmt::format("resetting the RAM image{}: loading {} again and starting it",
                          line ? " through its reset line" : "",
                          imageSource.hexFile())
            : std::string{line ? "resetting target through its reset line" : "resetting target"});
        if(line && ramImage) { jlink.setResetType(resetTypeLine); }
        try {
            if(ramImage) {
                jlink.flashRamImage(imageSource.hexFile(), **ramImage);
            } else if(line) {
                jlink.pulseResetPin();
            } else {
                jlink.resetTarget();
            }
        } catch(...) {
            if(line) {
                jlink.setResetType(parts_->ops.resetType.load(std::memory_order_relaxed));
                resetLineRequested_ = true;   // retried as asked
            }
            askAgain(targetResetFlag);
            throw;
        }
        if(line && ramImage) {
            jlink.setResetType(parts_->ops.resetType.load(std::memory_order_relaxed));
        }
        if(ramImage && imageSource.downloaded) { imageSource.downloaded(); }
        sayTool("resetting target succeeded");
        bootReplaced();
        // what a boot count the next boot finds lost is named by (an RP2350's RAM is not kept through its RUN line)
        parts_->boots.resetBy(ramImage ? "the printer loaded the RAM image again"
                              : line || resetByLine_
                                ? "the printer reset the chip through its reset line"
                                : "the printer reset the target");
        parts_->ops.haltRequested = false;   // the core runs again
        reset                     = true;
    }
    std::scoped_lock<std::mutex> const lock{resetOutcome_.mutex};
    resetOutcome_.serial         = covered;
    resetOutcome_.sessionsBefore = sessionCount();
    resetOutcome_.error          = std::move(error);
    return reset;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::runSession(TransportT&            jlink,
                                            std::stop_token const& stoken)
  -> std::optional<std::chrono::milliseconds> {
    // a check of another image reads its flash for long: what waits for this thread meanwhile - a flash that puts the
    // build's image there - is served at once, the session it would have begun is not missed
    bool                              left  = false;
    uc_log::printer::LeaveCheck const leave = [this, &left, &stoken] {
        left = left || replacePending(stoken);
        return left;
    };
    runSessionStart(jlink, leave);
    bool const allowed = !left && decodeAllowed(jlink, leave);
    if(left) { return std::nullopt; }
    if(!allowed) {
        holdAtGate(jlink, stoken);
        return std::nullopt;
    }
    // behind the check: it says which build's strings these are
    auto strings = imageSource.catalog();
    if(takeOtherImage(jlink, stoken)) { return std::nullopt; }
    // the announced-reset block is armed by the session, only after the session start's flash reads
    // (reader::AnnouncedResets); its address from the map file, once
    Session s{*this,
              jlink,
              std::move(strings),
              imageSource.announcedReset ? imageSource.announcedReset() : std::nullopt,
              stoken};
    if(s.rtt->ofAnotherImage()) { return std::nullopt; }   // (takeOtherImage, next)
    parts_->boots.sessionStart(jlink, s.rtt->sessionEpoch(), s.rtt->sessionBoots());
    // the block as the session found it: a session that ends at once (a reset the firmware announces right away)
    // came back all the same - its status is never set by a pass
    status            = s.started;
    auto const number = sessionCount_.fetch_add(1, std::memory_order_release) + 1;
    if(s.started.isRunning != 0) { runningSession_.store(number, std::memory_order_release); }
    // not health_.logRead() here: a session starts on the old block after every reconnect, and the stall ladder must
    // go on across them - only lines read set it back (readPass)
    silentConnections_ = 0;   // the target answers again
    std::optional<SessionEnd> end;
    // A reset the bit tells of here came between the look in front of the session (run) and now. In front of the
    // epoch the source began with, it is the boot the session reads, and may be complete: taken in a pass for a
    // reset from outside, it ended the session with that boot's own epoch as the one to see change, and the reader
    // waited for a boot with another - for ever on a target that boots no more. Behind it, the block is the old
    // boot's. Which of the two is not known here: a new session, which checks the firmware again, without that wait.
    if(s.epochFenced && parts_->gate.resetSinceLastLook(jlink)) {
        // what the rings hold first, as a pass that sees a reset does: behind the open, the block is the ended boot's
        // and its last lines are still in them - the next session begins at the new boot's block, they were gone
        auto const unfinished = s.drainAll(false).second;
        say(fmt::format("the target was reset while this RTT session began: a new RTT session{}",
                        resetCutText(s, unfinished, "of a line cut off by the reset")));
        handover_.awaitBlock = true;
        // behind the boot the source reads: that boot's end, where a later session reads it, is this reset
        toldResets_.toldAtBegin(s.rtt->sessionEpoch());
        end = SessionEnd::newBoot;
    }
    try {
        while(!end) { end = readPass(s, stoken); }
    } catch(...) {
        s.keepUnfinished("on a probe failure");
        s.settleUnprinted();
        throw;
    }
    auto const pause = endSession(s, *end, stoken);
    s.settleUnprinted();
    return pause;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::runSessionStart(TransportT&                        jlink,
                                                 uc_log::printer::LeaveCheck const& leave) -> void {
    if(!imageSource.onSessionStart) { return; }
    imageSource.onSessionStart(parts_->gate.read(jlink, leave), leave);
}

template<typename TransportT>
auto BasicRttReader<TransportT>::holdAtGate(TransportT&            jlink,
                                            std::stop_token const& stoken) -> void {
    say(
      "not decoding: the target runs another image than the build's files - the log waits in "
      "the "
      "target's rings until it is flashed (or the files match)");
    bool                              opened          = false;
    bool                              recovered       = false;
    auto const                        gateStart       = Clock::now();
    auto                              nextHealthCheck = gateStart + healthCheckPeriod;
    auto                              lastAnswer      = gateStart;
    uc_log::printer::LeaveCheck const leave = [this, &stoken] { return replacePending(stoken); };
    health_.beginWait();
    while(!leave()) {
        checkTargetAnswers(jlink, lastAnswer);
        parts_->ops.serve(jlink);
        serviceProbeListRequest();
        if(parts_->gate.resetSinceLastLook(jlink)) {
            break;
        }   // a new boot: a new session checks it again
        // "another image" may be a parked chip whose flash the boot ROM left unmapped
        if(Clock::now() > nextHealthCheck) {
            nextHealthCheck = Clock::now() + healthCheckPeriod;
            auto const action
              = health_.checkWhileWaiting(jlink, gateStart, parts_->ops.haltRequested);
            if(action != Health::Action::none) {
                targetResetFlag = targetResetFlag || action == Health::Action::printerReset;
                afterRecovery(action);
                recovered = true;
                break;
            }
        }
        Clock::sleep_for(decodeGatePoll);
        if(decodeAllowed(jlink, leave)) {
            opened = true;
            break;
        }
    }
    if(opened) { say("the files at hand match the target now: decoding"); }
    handover_.awaitBlock = recovered;   // reset: the new boot's block is waited for
}

template<typename TransportT>
auto BasicRttReader<TransportT>::readPass(Session&               s,
                                          std::stop_token const& stoken)
  -> std::optional<SessionEnd> {
    if(replacePending(stoken)) { return SessionEnd::stopOrReplace; }
    if(s.rtt->heldByAnother(false)) {
        Clock::sleep_for(haltPoll);
        return std::nullopt;
    }
    bool const haltedRecently = Clock::now() < s.lastHaltDetected + haltGracePeriod;
    // busy: a pass read bytes within busyHaltPoll - not just the pass before: in a burst a pass that read is followed
    // at once by one that finds the stream empty, and the 10 ms cadence came back in the middle of every burst
    bool const busy        = Clock::now() < s.lastBytesAt + busyHaltPoll;
    bool const haltPollDue = Clock::now() >= s.lastHaltPoll + (busy ? busyHaltPoll : haltPoll);
    if(haltPollDue) { s.lastHaltPoll = Clock::now(); }
    if(auto const end = pollAnnouncedReset(s, haltedRecently, busy)) { return end; }
    // DHCSR.S_RESET_ST: every pass - or, where the RTT epoch fences what a pass reads, only in the passes that
    // poll the halt state (a reset then shows in the next pass that reads bytes, DirectRtt::readAll; this poll
    // ends a session whose rings stay empty): one probe round trip a pass less. Read before the halt poll of the
    // same pass: the J-Link DLL's own DHCSR reads may clear the bit.
    if((!s.epochFenced || haltPollDue) && parts_->gate.resetSinceLastLook(s.jlink)) {
        // the reset that ended another client's failed flashing (its look waited for the target behind it): held
        // on, the source ends where the hold does
        if(s.rtt->heldByAnother(true)) {
            Clock::sleep_for(haltPoll);
            return std::nullopt;
        }
        // Someone else reset the target (picotool, a watchdog, the button). SEGGER's RTT reader carries on across
        // it and, once the new image or the boot ROM rewrites the control block, reads an old lap of a ring: take
        // what is there, then start over as after a reset of our own.
        sayNewBoot(s,
                   "the target was reset from outside the printer",
                   "of a line cut off by the reset",
                   haltedRecently);
        // a source that lags behind the target reads the boot's end in a later session, not in the drain
        toldResets_.told(s.rtt->sessionEpoch());
        return SessionEnd::newBoot;
    }
    auto const passed = s.rtt->readPass(s.passOuts);
    s.lastPassRead    = s.decodeRead(passed, haltedRecently, s.rtt->reinitSeen()) != 0;
    if(s.lastPassRead) { s.lastBytesAt = Clock::now(); }
    bool morePending = s.lastPassRead;
    for(std::size_t i = 0; i != s.passOuts.size(); ++i) {   // a ring that filled its chunk has more
        morePending
          = morePending || (!s.passOuts[i].empty() && passed[i].size() == s.passOuts[i].size());
    }
    if(s.decoder.takePrinted()) {
        s.printedAny  = true;
        s.lastMessage = Clock::now();
        s.quietWarned = false;
        health_.logRead();
    }
    if(s.rtt->reinitSeen()) {
        // A boot re-initialised the RTT block (a reset nobody announced: the RTT epoch moved). What was read
        // across it is dropped; the next session starts at the new block's first byte.
        if(auto const l = s.rtt->landed()) { sayLanded(*l); }
        bool const toldBefore = toldResets_.bootRead(s.rtt->sessionEpoch());
        sayNewBoot(s,
                   toldBefore ? "the log goes on in the boot behind the reset told before"
                              : "the target booted again (its RTT block was re-initialised)",
                   "of a line cut off by the reset",
                   haltedRecently);
        return SessionEnd::newBoot;
    }
    serviceDuplex(s, passed);
    // the connection and the halt state every haltPoll (busyHaltPoll while passes read bytes), not every pass: each is
    // a request a probe serves in front of its pump (a Status a pass put a hole into a small ring's burst)
    if(haltPollDue) {
        s.jlink.checkConnected();
        // what the probe's answer brought: its clock as it is now
        if constexpr(requires { s.jlink.inUse(); }) { noteProbe(s.jlink); }
        parts_->ops.halted = s.jlink.isHalted();
    }
    noteHalt(s);
    Status const current = s.rtt->status();
    status               = current;
    // The block's id gone: a reboot (a boot ROM or the new image's init cleared it) whose S_RESET_ST this session
    // has not looked at yet - with the epoch fence only every busyHaltPoll. As a "lost connection" the next connect
    // threw the reset bit away and started without waiting for the block: the health checks of that wait (a chip
    // the DLL parked in its boot ROM) never ran. The next session waits for the block, as after a reset.
    if(current.isRunning == 0 && s.blockInfo.address != 0) {
        bool const reset = parts_->gate.resetSinceLastLook(s.jlink);
        if(reset || !controlBlockPresent(s.jlink, s.blockInfo.address)) {
            say(
              fmt::format("the RTT control block at {:#010x} is gone{}: a new RTT "
                          "session once it is back",
                          s.blockInfo.address,
                          reset ? " after a reset from outside" : ""));
            handover_.awaitBlock = true;
            if(reset) {
                handover_.endedEpoch = s.rtt->sessionEpoch();
                toldResets_.told(s.rtt->sessionEpoch());
            }
            return SessionEnd::newBoot;
        }
    }
    if(current.isRunning == 0 || current.numUpBuffers != s.started.numUpBuffers
       || current.numDownBuffers != s.started.numDownBuffers)
    {
        throw std::runtime_error("lost connection");
    }
    warnIfQuiet(s);
    if(auto const end = checkQuietTarget(s)) { return end; }
    // no pause after a pass that found bytes: the target is writing, the next pass reads at once
    if(!morePending) { Clock::sleep_for(std::chrono::milliseconds{1}); }
    serviceProbeListRequest();
    parts_->ops.serve(s.jlink);
    return std::nullopt;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::sayNewBoot(Session&         s,
                                            std::string_view what,
                                            std::string_view cut,
                                            bool             haltedRecently) -> void {
    auto const unfinished = s.drainAll(haltedRecently).second;
    say(fmt::format("{}: a new RTT session{}", what, resetCutText(s, unfinished, cut)));
    handover_.awaitBlock = true;
    handover_.endedEpoch = s.rtt->sessionEpoch();
}

template<typename TransportT>
auto BasicRttReader<TransportT>::resetCutText(Session&         s,
                                              std::size_t      unfinished,
                                              std::string_view cut) -> std::string {
    if(!s.rtt->drainLeftSome()) { return unfinishedText(unfinished, cut); }
    // The drain did not read the rings to their write offsets (a probe whose stream had no room): the ended boot's
    // rest is read into the place the next session begins at, and a record cut here goes on there - not cut by the
    // reset at all. Dropped, its tail came as corrupted bytes and the record was lost without a word.
    s.keepUnfinished("at a reset whose drain did not read the rings to their end");
    return keptText(unfinished);
}

template<typename TransportT>
auto BasicRttReader<TransportT>::keptText(std::size_t bytes) -> std::string {
    if(bytes == 0) { return {}; }
    return fmt::format(
      " ({} byte{} of an unfinished line kept: the next session goes on with them where it reads "
      "on in the same boot)",
      bytes,
      bytes == 1 ? "" : "s");
}

template<typename TransportT>
auto BasicRttReader<TransportT>::unfinishedText(std::size_t      bytes,
                                                std::string_view what) -> std::string {
    if(bytes == 0) { return {}; }
    return fmt::format(" ({} byte{} {} dropped)", bytes, bytes == 1 ? "" : "s", what);
}

template<typename TransportT>
auto BasicRttReader<TransportT>::pollAnnouncedReset(Session& s,
                                                    bool     haltedRecently,
                                                    bool     busy) -> std::optional<SessionEnd> {
    auto const request = s.announce.pendingRequest(s.jlink, busy);
    if(!request) { return std::nullopt; }
    Clock::sleep_for(uc_log::printer::reader::AnnouncedResets<TransportT>::drain);
    auto const unfinished = s.drainAll(haltedRecently).second;
    if(!s.announce.stillPending(s.jlink, *request)) {
        // The firmware's wait ran out, and the reset is under way - but the boot behind it sets up its control block
        // only some time into its start, and the old boot's block and rings stay in RAM until then: the next session
        // may read on in them. A record this session ended inside goes on there; its head goes along (keepUnfinished),
        // continued where the next session reads the same boot, said as dropped where it reads a new one.
        s.keepUnfinished("at a reset the target announced and did before the printer answered");
        say(fmt::format(
          "the target announced a reset and did it before the printer answered: a new RTT "
          "session{}",
          keptText(unfinished)));
        handover_.awaitBlock = true;
        return SessionEnd::newBoot;
    }
    if(s.rtt->endedAtABoot()) {
        // The source ended at a boot in front of the one that asks (a probe's stream: the boot it read, then the
        // next one's beginning): no drain of it reaches what the target's rings hold now. Answered from it, the
        // asking boot's log stayed unread behind the ack - handed out a session late at best, gone with the reset
        // where nothing read it. The next session reads that boot and answers; the firmware waits for it.
        say(fmt::format(
          "the target announced a reset in a boot behind the one this RTT session read: "
          "a new RTT session reads it and answers{}",
          unfinishedText(unfinished, "of a line cut off by the boot")));
        return SessionEnd::newBoot;
    }
    auto const pause = s.announce.takePause(*request);
    // a source whose reading goes on without the reader (a probe's) is told the pause: back on its place behind it,
    // and read for after it where not back (a printer killed in it); what was read up to the close is decoded too
    s.rtt->stopForReset(pause);
    auto const rest = s.drainAll(haltedRecently).second;
    if(!s.announce.stillPending(s.jlink, *request)) {
        // The firmware's wait for the ack ran out while the rings were drained (a second core that logs on behind
        // the announcing one keeps a drain through a probe going past it). Its new boot has set up
        // its control block and its announce block by now: the id cleared and the ack written there hid that block
        // from every session (the boot passed unread). Nothing is written; the pause the source was told stands, and
        // the next session finds the block that is there. (The look and the writes behind it are one probe round
        // trip apart, well inside the boot ROM's start; a write landing that early is overwritten by the boot's own
        // set-up.)
        s.keepUnfinished(
          "at a reset the target announced and did while the printer drained its rings");
        say(fmt::format(
          "the target announced a reset and did it while the printer drained its rings "
          "(its wait for the answer ran out): nothing written into the new boot, the probe "
          "stays off it for {} ms{}",
          pause.count(),
          keptText(rest)));
        return SessionEnd::announced;
    }
    say(fmt::format("the target announced a reset: the probe stays off it for {} ms{}",
                    pause.count(),
                    unfinishedText(rest, "of an unfinished line")));
    if(s.blockInfo.address != 0) { s.jlink.writeWord(s.blockInfo.address, 0); }
    s.announce.ack(s.jlink, *request);
    return SessionEnd::announced;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::serviceDuplex(Session&                              s,
                                               std::span<std::span<std::byte> const> passed)
  -> void {
    for(auto const& dc : s.channelMap.duplexChannels) {
        if(dc.upIndex && duplexBridge.sendToClient) {
            auto const data
              = *dc.upIndex < passed.size() ? passed[*dc.upIndex] : std::span<std::byte>{};
            if(!data.empty()) {
                s.lastMessage = Clock::now();   // live duplex traffic proves the link is alive
                duplexBridge.sendToClient(dc.ordinal, data);
            }
        }
        if(duplexBridge.peekFromClient && duplexBridge.consumeFromClient) {
            auto const pending = duplexBridge.peekFromClient(dc.ordinal, s.duplexOut);
            if(pending == 0) { continue; }
            auto const written
              = s.rtt->rttWrite(dc.downIndex,
                                std::span<std::byte const>{s.duplexOut}.first(pending));
            if(written != 0) { duplexBridge.consumeFromClient(dc.ordinal, written); }
        }
    }
}

template<typename TransportT>
auto BasicRttReader<TransportT>::noteHalt(Session& s) -> void {
    auto& ops = parts_->ops;
    if(std::exchange(ops.resumed, false)) { s.wasHalted = false; }
    bool const halted = ops.halted;
    if(halted) {
        s.lastHaltDetected = Clock::now();
        if(!s.wasHalted) {
            if(ops.haltRequested) {
                sayTool("core halted by a control-socket halt request");
            } else {
                sink_.messages.halt(uc_log::printer::reader::captureHalt(s.jlink));
            }
        }
    }
    s.wasHalted = halted;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::warnIfQuiet(Session& s) -> void {
    auto const quietSeconds = noLogTimeoutSeconds_.load();
    if(quietSeconds == 0 || s.quietWarned
       || Clock::now() <= s.lastMessage + std::chrono::seconds{quietSeconds})
    {
        return;
    }
    s.quietWarned = true;
    say(fmt::format("no log messages for {} s, link is alive", quietSeconds));
}

template<typename TransportT>
auto BasicRttReader<TransportT>::checkQuietTarget(Session& s) -> std::optional<SessionEnd> {
    if(Clock::now() <= s.lastMessage + stallCheckAfter || Clock::now() <= s.nextStallCheck) {
        return std::nullopt;
    }
    s.nextStallCheck  = Clock::now() + stallCheckAfter;
    auto const action = health_.checkQuietSession(s.jlink, s.lastMessage);
    if(action == Health::Action::printerReset) {
        askAgain(targetResetFlag);   // the printer's ordinary reset: the rings are drained first
        return SessionEnd::stopOrReplace;
    }
    if(action == Health::Action::recovered || action == Health::Action::resetLine) {
        handover_.awaitBlock = true;   // the next session waits for the new boot's block
        afterRecovery(action);
        return SessionEnd::recovered;
    }
    return std::nullopt;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::endSession(Session&               s,
                                            SessionEnd             end,
                                            std::stop_token const& stoken)
  -> std::optional<std::chrono::milliseconds> {
    if(end == SessionEnd::stopOrReplace) {
        try {
            auto const before = s.drainAll(true).first;
            s.rtt->stop();
            auto const [after, unfinished] = s.drainAll(true);
            sayTool(fmt::format("the session ends: {} + {} bytes read and decoded at its end",
                                before,
                                after));
            if(unfinished != 0) {
                say(fmt::format("the session ends: {}", unfinishedLines(s, unfinished)));
            }
        } catch(std::exception const& e) {
            sayToolError(fmt::format("draining at the end of the session: {}", e.what()));
        }
    }
    if(stoken.stop_requested()) { s.announce.disarm(s.jlink); }
    if(end == SessionEnd::announced) { return s.announce.pause(); }
    return std::nullopt;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::unfinishedLines(Session&    s,
                                                 std::size_t unfinished) -> std::string {
    std::string where;
    for(auto const& [upIndex, channel] : s.channels) {
        if(channel.buffer.empty()) { continue; }
        where += fmt::format(" [ch {}: {:02x}]",
                             upIndex,
                             fmt::join(std::span{channel.buffer}.first(
                                         std::min<std::size_t>(channel.buffer.size(), 40)),
                                       " "));
    }
    return fmt::format("{} byte{} of an unfinished line dropped{}",
                       unfinished,
                       unfinished == 1 ? "" : "s",
                       where);
}

template<typename TransportT>
auto BasicRttReader<TransportT>::pauseForAnnouncedReset(std::stop_token const&    stoken,
                                                        std::chrono::milliseconds pause) -> void {
    pausedForReset_ = true;
    auto const end  = Clock::now() + pause;
    while(!stoken.stop_requested() && Clock::now() < end) {
        parts_->ops.failAll(std::string{pausedMessage});
        Clock::sleep_for(std::chrono::milliseconds{10});
    }
    pausedForReset_ = false;
    parts_->ops.failAll(std::string{pausedMessage});
    // the next session waits for the new boot's control block (its id was cleared)
    handover_.awaitBlock = true;
    // a printer stopped during the pause does not connect again (the reader loop ends):
    // saying so would make a park in the reboot look like this printer's doing
    sayTool(stoken.stop_requested() ? "the printer stops during an announced reset: no new session"
                                    : "the announced reset is over: connecting again");
}

template<typename TransportT>
auto BasicRttReader<TransportT>::ramImageStart() const
  -> std::optional<uc_log::printer::RamImageStartResult> {
    if(!imageSource.ramImage) { return std::nullopt; }
    return imageSource.ramImage();
}

template<typename TransportT>
template<typename Reported>
auto BasicRttReader<TransportT>::awaitOutcome(Outcome&                     outcome,
                                              Reported const&              reported,
                                              Clock::time_point            end,
                                              std::function<bool()> const& cancelled) -> Awaited {
    std::optional<std::uint64_t> session;
    while(Clock::now() < end && !(cancelled && cancelled())) {
        Clock::sleep_for(std::chrono::milliseconds{20});
        if(!session) {
            std::scoped_lock<std::mutex> const lock{outcome.mutex};
            if(!reported(outcome.serial)) { continue; }
            if(!outcome.error.empty()) { return Awaited{true, false, outcome.error}; }
            // a session that began while the request was on its way belongs to the image before the flash
            session = outcome.sessionsBefore;
        }
        if(runningSession_.load(std::memory_order_acquire) > *session) {
            return Awaited{true, true, {}};
        }
    }
    return Awaited{session.has_value(), false, {}};
}

template<typename TransportT>
auto BasicRttReader<TransportT>::setOutcome(Outcome&      o,
                                            std::string   error,
                                            std::uint64_t sessions) -> void {
    std::scoped_lock<std::mutex> const lock{o.mutex};
    ++o.serial;
    o.sessionsBefore = sessions;
    o.error          = std::move(error);
}

template<typename TransportT>
auto BasicRttReader<TransportT>::getStatus() const -> Status {
    return status;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::linkStatus() const -> LinkStatus {
    Status const st = status;
    return LinkStatus{st.numBytesTransferred,
                      st.numBytesRead,
                      st.hostOverflowCount,
                      st.isRunning,
                      st.numUpBuffers,
                      st.numDownBuffers};
}

template<typename TransportT>
auto BasicRttReader<TransportT>::resetJLink() -> void {
    jlinkResetFlag = true;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::accessTarget(std::span<TargetOp const> ops,
                                              std::chrono::milliseconds timeout) -> TargetResult {
    if(pausedForReset_) { return std::unexpected{std::string{pausedMessage}}; }
    if(connectionPending()) {
        return std::unexpected{std::string{
          "the printer connects to another debug probe: ask again once it is connected"}};
    }
    return parts_->ops.access(ops, timeout);
}

template<typename TransportT>
auto BasicRttReader<TransportT>::rttBytes() const -> std::uint64_t {
    return rttBytes_.load(std::memory_order_relaxed);
}

template<typename TransportT>
auto BasicRttReader<TransportT>::probeInUse() const -> std::optional<uc_log::printer::ProbeInUse> {
    std::scoped_lock<std::mutex> const lock{probeInUseMutex_};
    return probeInUse_;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::sessionCount() const -> std::uint64_t {
    return sessionCount_.load(std::memory_order_acquire);
}

template<typename TransportT>
auto BasicRttReader<TransportT>::isHalted() const -> bool {
    return parts_->ops.halted;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::flashAndWait(std::chrono::milliseconds    timeout,
                                              std::function<bool()> const& cancelled)
  -> std::expected<void,
                   std::string> {
    std::uint64_t serial{};
    {
        std::scoped_lock<std::mutex> const lock{flashOutcome_.mutex};
        serial = flashOutcome_.serial;
    }
    auto const end = Clock::now() + timeout;
    flashAttempt   = 0;
    askFlash();
    auto const a = awaitOutcome(
      flashOutcome_,
      [serial](std::uint64_t now) { return now != serial; },
      end,
      cancelled);
    if(a.ok) { return {}; }
    if(!a.error.empty()) { return std::unexpected{a.error}; }
    // withdrawn, or it would fire whenever a target shows up
    if(!a.taken && flashFlag.exchange(false)) {
        return std::unexpected{std::string{
          Clock::now() < end ? "not flashed: cancelled (the request is withdrawn)"
                             : "not flashed: no target connected (the request is withdrawn)"}};
    }
    return std::unexpected{std::string{a.taken ? "flashed, but the log did not come back"
                                       : Clock::now() < end ? "cancelled"
                                                            : "timed out"}};
}

template<typename TransportT>
auto BasicRttReader<TransportT>::resetAndWait(std::chrono::milliseconds    timeout,
                                              std::function<bool()> const& cancelled,
                                              bool line) -> std::expected<void,
                                                                          std::string> {
    // counted before the flag is set, so the reset that takes the flag covers this number
    auto const request = ++resetRequests_;
    auto const end     = Clock::now() + timeout;
    if(line) { resetLineRequested_ = true; }   // before the flag: the reset that takes it sees it
    targetResetFlag = true;
    auto const a    = awaitOutcome(
      resetOutcome_,
      [request](std::uint64_t now) { return now >= request; },
      end,
      cancelled);
    if(a.ok) { return {}; }
    if(!a.error.empty()) { return std::unexpected{"not reset: " + a.error}; }
    // withdrawn, or it would reset the board whenever it comes back
    if(!a.taken && targetResetFlag.exchange(false)) {
        resetLineRequested_ = false;
        return std::unexpected{std::string{
          Clock::now() < end ? "not reset: cancelled (the request is withdrawn)"
                             : "not reset: no target connected (the request is withdrawn)"}};
    }
    return std::unexpected{std::string{a.taken              ? "reset, but the log did not come back"
                                       : Clock::now() < end ? "cancelled"
                                                            : "timed out"}};
}

template<typename TransportT>
auto BasicRttReader<TransportT>::setConnection(ConnectionSettings settings) -> void {
    {
        std::scoped_lock<std::mutex, std::mutex> const lock{connectionMutex, probeInUseMutex_};
        pendingConnection = std::move(settings);
        // what waits is meant for the board in use until now, what is asked from here on for the next one's
        bool const flash    = flashFlag.exchange(false);
        bool const reset    = targetResetFlag.exchange(false);
        resetLineRequested_ = false;
        requestDropped_     = requestDropped_ || flash || reset;
        probeInUse_.reset();
    }
    jlinkResetFlag = true;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::refreshProbes(ProbeKinds /*kinds*/) -> void {
    probeListRequest = true;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::getProbes() const -> ProbeList {
    std::scoped_lock<std::mutex> lock{probesMutex};
    return probes_;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::getProbesVersion() const -> std::uint64_t {
    return probesVersion_.load(std::memory_order_acquire);
}

template<typename TransportT>
auto BasicRttReader<TransportT>::resetTarget() -> void {
    targetResetFlag = true;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::isRamImage() const -> bool {
    return static_cast<bool>(imageSource.ramImage);
}

template<typename TransportT>
auto BasicRttReader<TransportT>::isPausedForReset() const -> bool {
    return pausedForReset_;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::flash() -> void {
    askFlash();
}

template<typename TransportT>
auto BasicRttReader<TransportT>::askFlash() -> void {
    flashFlag = true;
    ++flashesAsked_;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::isFlashing() const -> bool {
    return flashFlag || flashing_;
}

template<typename TransportT>
auto BasicRttReader<TransportT>::setNoLogTimeout(std::uint32_t seconds) -> void {
    noLogTimeoutSeconds_ = seconds;
}
