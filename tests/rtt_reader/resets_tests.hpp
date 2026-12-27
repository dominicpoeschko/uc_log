#pragma once

// rtt_reader tests: resets and flashes, outside resets, announced resets and their late answers. Included only by
// rtt_reader_tests.cpp (one binary for every rtt_reader case); the fake J-Link and the shared pieces:
// support/FakeJLink.hpp.
#include "support/Check.hpp"
#include "support/FakeJLink.hpp"
#include "uc_log/printer/StopSignals.hpp"

#include <array>
#include <csignal>

namespace uc_log_test_rtt_reader::resets {

inline void resetsAndFlashes() {
    Scenario                              s;
    auto&                                 shared = s.shared;
    std::vector<JLink::MemoryWrite> const commands{
      JLink::MemoryWrite{0x4001A004, 0x01000000},
      JLink::MemoryWrite{0x4001B004, 0x01000000}
    };
    {
        std::atomic<int>      sessionStarts{0};
        std::atomic<unsigned> sessionByte{0};
        auto const            sessionStart
          = [&](uc_log::printer::DirectMemoryRead const& read, uc_log::printer::LeaveCheck const&) {
                std::array<std::byte, 1> b{};
                if(read(0x20000042, b)) { sessionByte = std::to_integer<unsigned>(b[0]); }
                ++sessionStarts;
            };
        ReaderUnderTest under{
          {.image = {.onSessionStart = sessionStart}, .options = {.preResetCommands = commands}}
        };
        [[maybe_unused]] Reader&    reader    = *under.reader;
        [[maybe_unused]] Collected& collected = under.said;
        std::atomic<std::uint64_t>  sessionAtReset{0};
        shared.onReset    = [&]() { sessionAtReset = reader.sessionCount(); };
        auto const before = reader.sessionCount();
        auto const r      = reader.resetAndWait(5000ms);
        CHECK(r.has_value() && shared.resets.load() >= 1 && reader.sessionCount() > before,
              "resetAndWait: a new session");
        CHECK(reader.sessionCount() > sessionAtReset.load(),
              "resetAndWait returns with a session begun after the reset");

        // a reset requested while a session is starting: that session is not the reset's
        shared.holdSessionStart = true;
        auto const built        = shared.constructions.load();
        reader.resetJLink();
        CHECK(waitFor([&]() { return shared.constructions.load() > built; }, 3000ms),
              "a session is starting");
        auto const                       resetsBefore = shared.resets.load();
        std::expected<void, std::string> during{std::unexpected{std::string{"not run"}}};
        Clock::Thread                    requester{[&]() { during = reader.resetAndWait(5000ms); }};
        Clock::sleep_for(50ms);
        shared.holdSessionStart = false;
        requester.join();
        CHECK(during.has_value() && shared.resets.load() > resetsBefore,
              "resetAndWait during a session start waits for its reset");
        CHECK(reader.sessionCount() > sessionAtReset.load(), "and for a session begun after it");

        // through the reset line ("reset" with "line": true): that one reset by one pulse of the pin (not J-Link
        // reset type 2, whose strategy pulses an RP2350's RUN three times), the next ordinary reset by the configured
        // type again
        auto const lineBefore  = shared.resetLineResets.load();
        auto const pulseBefore = shared.resetLinePulses.load();
        auto const viaLine     = reader.resetAndWait(5000ms, {}, true);
        CHECK(viaLine.has_value() && shared.resetLineResets.load() == lineBefore + 1
                && shared.resetLinePulses.load() == pulseBefore + 1,
              "resetAndWait through the reset line: one pulse of the pin");
        auto const plain = reader.resetAndWait(5000ms);
        CHECK(plain.has_value() && shared.resetLineResets.load() == lineBefore + 1,
              "the reset after it is the ordinary one again");
        shared.onReset = nullptr;
        {
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            CHECK(shared.preResetAtLastReset == commands,
                  "the pre-reset commands reach the transport before its reset");
        }
        auto const f = reader.flashAndWait(8000ms);
        CHECK(f.has_value() && shared.flashes.load() == 1, "flashAndWait flashes once");
        shared.flashFailures = 1;
        auto const again     = reader.flashAndWait(12000ms);
        CHECK(again.has_value() && shared.flashes.load() == 2, "one failed download is retried");
        shared.flashFailures  = 3;
        auto const beforeFail = reader.sessionCount();
        auto const failed     = reader.flashAndWait(12000ms);
        CHECK(waitFor([&]() { return reader.sessionCount() > beforeFail; }, 5000ms),
              "after a failed flash the log comes back");
        CHECK(!failed.has_value() && failed.error().contains("fake flash failure"),
              "three failed downloads are reported, not retried for ever");
        CHECK(shared.flashes.load() == 2 && !reader.isFlashing(),
              "and the flash request is dropped");
        CHECK(sessionStarts.load() >= 2 && sessionByte.load() == 0x42, "session start callback");
        CHECK(!reader.isRamImage(), "an ordinary image by default");
        CHECK(!collected.anyMessageContains("reset from outside"),
              "the printer's own resets and flashes are not taken for one from outside");
    }

    // a RAM image: flash and reset load it and start it, and never reset after that (a reader of its own: the image
    // source is fixed for a reader's life)
    {
        JLink::RamImageStart const start{0x2000'0000, 0x2008'2000, 0x2000'0199};
        std::atomic<bool>          mapped{true};   // false: where it starts is unknown
        auto const                 ramStart = [&]() {
            return mapped
                   ? uc_log::printer::RamImageStartResult{start}
                   : uc_log::printer::RamImageStartResult{std::unexpected{std::string{"no map"}}};
        };
        std::atomic<int> downloads{0};
        ReaderUnderTest  under{
          {.image   = {.ramImage = ramStart, .downloaded = [&downloads] { ++downloads; }},
           .options = {.preResetCommands = commands}}
        };
        [[maybe_unused]] Reader&    reader    = *under.reader;
        [[maybe_unused]] Collected& collected = under.said;
        CHECK(reader.isRamImage(), "a RAM image once told");
        CHECK(waitFor([&]() { return reader.getStatus().isRunning != 0; }, 5000ms),
              "a RAM image's session runs");
        auto const ramResetsBefore = shared.resets.load();
        auto const flashesBefore   = shared.flashes.load();
        auto const sessionsRam     = reader.sessionCount();
        auto const ram             = reader.flashAndWait(8000ms);
        CHECK(ram.has_value() && shared.ramFlashes.load() == 1 && downloads == 1,
              "a RAM image is loaded and started");
        CHECK(reader.sessionCount() > sessionsRam, "and its log comes back");
        CHECK(shared.resets.load() == ramResetsBefore && shared.flashes.load() == flashesBefore,
              "no reset after it (that would boot flash), no plain download");
        {
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            CHECK(shared.lastRamStart == start, "started at its vector table");
            CHECK(shared.preResetAtLastReset == commands, "the pre-reset commands are there too");
        }
        auto const ramReset = reader.resetAndWait(5000ms);
        CHECK(ramReset.has_value() && shared.ramFlashes.load() == 2
                && shared.resets.load() == ramResetsBefore,
              "a reset of a RAM image loads it again instead of a reset");
        CHECK(downloads == 2, "what is on the target then is the hex file's image: told");

        // where it starts is unknown (no map symbol, no table in the hex): told, not tried
        mapped              = false;
        auto const t0       = Clock::now();
        auto const noReset  = reader.resetAndWait(5000ms);
        auto const tookLong = Clock::now() - t0 > 3000ms;
        CHECK(!noReset && noReset.error() == "not reset: no map" && !tookLong,
              "a reset says why at once");
        auto const noFlash = reader.flashAndWait(12000ms);
        CHECK(!noFlash && noFlash.error() == "no map", "so does a flash");
        CHECK(shared.ramFlashes.load() == 2 && shared.resets.load() == ramResetsBefore
                && downloads == 2,
              "and neither touches the target");
        // the failed download ended the session
        CHECK(waitFor([&]() { return reader.getStatus().isRunning != 0; }, 5000ms),
              "the log comes back after the refused flash");
        CHECK(!collected.anyMessageContains("reset from outside"),
              "a RAM image's loads are not taken for a reset from outside");
    }
}

inline void outsideResetStartsOver() {
    Scenario s;
    auto&    shared = s.shared;
    // where the map says the control block is (a rebuild changes it)
    std::atomic<std::uint32_t>  blockAddress{0x20000100};
    ReaderUnderTest             under{{.block = [&blockAddress]() {
        return uc_log::printer::RttBlockInfo{blockAddress.load(), 1};
    }}};
    [[maybe_unused]] Reader&    reader    = *under.reader;
    [[maybe_unused]] Collected& collected = under.said;
    // a running session first: what it read at its start is the baseline the change below is seen against
    shared.feed(makeFrame(0));
    CHECK(waitFor([&]() { return collected.anyEntryContains("hello from target"); }, 3000ms),
          "frame decoded through the reader loop");
    // a reset from outside (picotool, a watchdog): SEGGER's reader would read an old lap of a
    // ring once the new image rewrites the control block, so the session starts over - after the
    // lines already read, without the rest of a line the reset cut off
    {
        CHECK(!collected.anyMessageContains("reset from outside"),
              "the printer's own resets and flashes are not taken for one from outside");
        auto const sessions = reader.sessionCount();
        auto const built    = shared.constructions.load();
        auto const hellos   = [&]() {
            std::scoped_lock<std::mutex> const lock{collected.mutex};
            return std::ranges::count_if(collected.entries, [](auto const& e) {
                return e.contains("hello from target");
            });
        };
        auto const before = hellos();
        {
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            auto const                         frame = makeFrame(0);
            shared.upData.insert(shared.upData.end(), frame.begin(), frame.end());
            shared.upData.insert(shared.upData.end(), frame.begin(), frame.begin() + 2);
            shared.coreWasReset = true;
        }
        CHECK(waitFor([&]() { return collected.anyMessageContains("reset from outside"); }, 3000ms),
              "a reset from outside is told as a status message");
        CHECK(waitFor([&]() { return reader.sessionCount() > sessions; }, 3000ms)
                && shared.constructions.load() > built,
              "and a new session starts");
        CHECK(hellos() == before + 1, "the line read before the reset is kept, once");
        CHECK(waitFor(
                [&]() {
                    return collected.anyMessageContains(
                      "2 bytes of a line cut off by the reset dropped");
                },
                3000ms),
              "the cut-off line is dropped and counted");
        CHECK(!collected.anyErrorContains("resync"), "and does not show up as a stuck frame");
        auto const after = reader.sessionCount();
        Clock::sleep_for(200ms);
        CHECK(reader.sessionCount() == after, "one new session, not one per pass");

        // into a boot ROM that clears the block: the next session waits for it, quietly
        shared.blockGone    = true;
        shared.coreWasReset = true;
        CHECK(waitFor(
                [&]() { return collected.anyMessageContains("waiting for the RTT control block"); },
                3000ms),
              "a session after a reset from outside waits for the control block");
        auto const waiting = reader.sessionCount();
        Clock::sleep_for(300ms);
        CHECK(reader.sessionCount() == waiting, "and starts no session while it is gone");
        {
            std::array<uc_log::printer::TargetOp, 1> const piece{
              uc_log::printer::target_op::Read{0x20000010, 4}
            };
            CHECK(reader.accessTarget(piece, 2000ms).has_value(),
                  "memory reads are served meanwhile");
        }
        shared.blockGone = false;
        CHECK(waitFor([&]() { return reader.sessionCount() > waiting; }, 3000ms),
              "the session starts once the block is back");

        // the files changed to another image (its map: another block address) and a reset: the wait is at that
        // address, where nothing is; the files back - the wait follows the map and the session starts
        blockAddress        = 0x20000300;
        shared.coreWasReset = true;
        CHECK(waitFor([&]() { return collected.anyMessageContains("control block at 0x20000300"); },
                      3000ms),
              "the wait is where the map says");
        auto const atOther = reader.sessionCount();
        Clock::sleep_for(300ms);
        CHECK(reader.sessionCount() == atOther,
              "no session while the map points where no block is");
        blockAddress = 0x20000100;
        CHECK(
          waitFor([&]() { return reader.sessionCount() > atOther; }, 3000ms),
          "the map back at the block: the session starts (it waited for good at the old address)");
    }
}

// The wait for the control block asks whether its answers are still of what is on the target: files that follow it (the
// block of another build) end the wait where that block is - soon, a small ring is full a moment behind the boot.
inline void answersFollowInTheWait() {
    Scenario                   s;
    auto&                      shared = s.shared;
    std::atomic<std::uint32_t> blockAddress{0x20000100};
    std::atomic<int>           asked{0};
    std::atomic<int>           readable{0};
    std::atomic<bool>          follows{false};
    ReaderUnderTest            under{
      {.block = [&] { return uc_log::printer::RttBlockInfo{blockAddress, 1}; },
       .image = {.stillWaiting = [&](uc_log::printer::DirectMemoryRead const& read) {
           std::array<std::byte, 4> word{};
           if(read(FakeTransport::Shared::ramBase, word)) { ++readable; }
           ++asked;
           return follows && blockAddress.exchange(0x20000100) != 0x20000100;
       }}}
    };
    Reader& reader = *under.reader;
    shared.feed(makeFrame(0));
    CHECK(waitFor([&] { return under.said.anyEntryContains("hello from target"); }, 3000ms),
          "a session runs");
    CHECK(asked == 0, "not asked in a session");
    // the files are another build's: its block is where nothing is
    blockAddress        = 0x20000300;
    shared.coreWasReset = true;
    CHECK(waitFor([&] { return asked >= 2; }, 8000ms), "asked again and again in the wait");
    CHECK(under.said.anyMessageContains("control block at 0x20000300"),
          "which is at their address");
    CHECK(readable == asked, "with the target's memory to read");
    auto const sessions = reader.sessionCount();
    follows             = true;
    CHECK(waitFor([&] { return reader.sessionCount() > sessions; }, 4000ms),
          "the files of what is on the target: the session starts at their block");
    // another tool's flashing of a build made anew, seen as a reset: its boot's log is waited for at the block of the
    // build before, and there is nothing
    blockAddress        = 0x20000300;
    auto const before   = reader.sessionCount();
    auto const start    = Clock::now();
    shared.coreWasReset = true;
    CHECK(waitFor([&] { return reader.sessionCount() > before; }, 4000ms)
            && Clock::now() - start < 100ms,
          "read a moment behind its reset, not at the next look at the target's health");
}

// The files that follow in the wait have the RTT epoch elsewhere too: the ended boot's stands at the old place for
// good, and the word at the new one may have its value.
inline void epochFollowsInTheWait() {
    using Shared = FakeTransport::Shared;
    Scenario                                 s;
    auto&                                    shared   = s.shared;
    static constexpr std::uint32_t           epochAt  = Shared::ramBase + 0xF0;
    static constexpr std::uint32_t           movedTo  = Shared::ramBase + 0x800;
    static constexpr std::uint32_t           movedWas = movedTo + 0xF0;
    static constexpr std::array<RingSpec, 1> movedRing{
      RingSpec{.buffer = movedTo + 0x100, .size = 256}
    };
    RamTarget         target{shared, 0xB00, oneKiBRing};
    auto const        frame = makeFrame(0);
    std::atomic<bool> moved{false};
    std::atomic<bool> booted{false};
    {
        std::scoped_lock<std::mutex> const lock{shared.mutex};
        shared.ramReadDelay = 0ms;
        shared.putRam(epochAt, 20);
        target.rtt.produce(0, frame);
    }
    ReaderUnderTest under{
      {.block = [&] { return uc_log::printer::RttBlockInfo{moved ? movedTo : Shared::ramBase, 1}; },
       .catalogText = "hello direct",
       .image       = {.rttEpoch = [&] { return std::optional{moved ? movedWas : epochAt}; },
                       .stillWaiting =
                         [&](uc_log::printer::DirectMemoryRead const&) {
                       return booted && !moved.exchange(true);
                         }}}
    };
    auto const lines = [&] {
        std::scoped_lock<std::mutex> const lock{under.said.mutex};
        return std::ranges::count_if(under.said.entries,
                                     [](auto const& e) { return e.contains("hello direct"); });
    };
    CHECK(waitFor([&] { return lines() == 1; }, 4000ms), "a session runs");
    shared.coreWasReset = true;
    CHECK(
      waitFor([&] { return under.said.anyMessageContains("waiting for the RTT control block"); },
              4000ms),
      "a reset: another epoch is waited for");
    // another image boots: its block and its epoch elsewhere, the epoch of the ended boot's value
    std::optional<FakeRttBlock> block;
    {
        std::scoped_lock<std::mutex> const lock{shared.mutex};
        block.emplace(target.memory, movedTo, movedRing);
        shared.putRam(movedWas, 20);
        block->produce(0, frame);
    }
    booted = true;
    CHECK(waitFor([&] { return lines() == 2; }, 4000ms),
          "its epoch is one of its own: the session starts at its block");
    if(lines() != 2) { under.said.dump(); }
    under.reader.reset();
}

inline void announcedReset() {
    Scenario s;
    auto&    shared = s.shared;
    {
        std::scoped_lock<std::mutex> const lock{shared.mutex};
        shared.announce = {uc_log::host_rtt::announced_reset::magicValue, 0, 0, 0};
    }
    ReaderUnderTest             under{{.image = {.announcedReset = announceBlock}}};
    [[maybe_unused]] Reader&    reader    = *under.reader;
    [[maybe_unused]] Collected& collected = under.said;
    // an announced reset (Kvasir_SDK Runtime/AnnouncedReset.hpp): the printer arms the block, and on
    // a request drains the log, stops RTT, clears the control block id, writes the ack and closes
    // the session - and touches nothing until the pause is over, then connects again
    {
        using namespace uc_log::host_rtt::announced_reset;
        auto const sessions = reader.sessionCount();
        reader.resetJLink();
        auto const armed = [&]() {
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            return shared.announce[1] == hostArmed;
        };
        CHECK(waitFor([&]() { return reader.sessionCount() > sessions && armed(); }, 3000ms),
              "a session start arms the block");
        auto const hellos = [&]() {
            std::scoped_lock<std::mutex> const lock{collected.mutex};
            return std::ranges::count_if(collected.entries, [](auto const& e) {
                return e.find("hello from target") != std::string::npos;
            });
        };
        Clock::sleep_for(100ms);
        CHECK(!reader.isPausedForReset(), "no pause without a request");
        auto const before = hellos();
        auto const built  = shared.constructions.load();
        {
            // the firmware's last line, then its request
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            auto const                         frame = makeFrame(0);
            shared.upData.insert(shared.upData.end(), frame.begin(), frame.end());
            shared.announce[2] = 1;
        }
        CHECK(waitFor([&]() { return shared.resetting.load(); }, 3000ms), "the ack is written");
        auto const ackedAt = shared.ackedAt.load();   // the write itself, not when we noticed it
        {
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            CHECK(shared.announce[3] == 1, "ack = request");
            using Write           = std::pair<std::uint32_t, std::uint32_t>;
            auto const  idCleared = std::ranges::find(shared.writes, Write{0x20000100U, 0U});
            Write const ackWrite  = {FakeTransport::Shared::announceAddress + 12, 1U};
            CHECK(idCleared != shared.writes.end(), "the control block's id is cleared");
            CHECK(!shared.writes.empty() && shared.writes.back() == ackWrite,
                  "the ack is the last write");
        }
        CHECK(shared.rttStops.load() >= 1, "RTT is stopped before it");
        CHECK(hellos() == before + 1, "the last line before the reset is in the log");
        CHECK(
          waitFor([&]() { return collected.anyMessageContains("the target announced a reset"); },
                  3000ms),
          "told as a status message");
        CHECK(waitFor([&]() { return shared.open.load() == 0; }, 1000ms), "the session is closed");
        CHECK(reader.isPausedForReset(), "the reader is paused");
        {
            std::array<uc_log::printer::TargetOp, 1> const piece{
              uc_log::printer::target_op::Read{0x20000010, 4}
            };
            auto const t0     = Clock::now();
            auto const result = reader.accessTarget(piece, 2000ms);
            CHECK(!result && result.error().contains("announced reset")
                    && Clock::now() - t0 < 100ms,
                  "a memory access during the pause fails at once");
        }
        // the chip reboots for ~1 s; then the new boot's .data: a fresh block and the RTT id
        Clock::sleep_until(ackedAt + 1000ms);
        {
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            shared.announce = {magicValue, 0, 0, 0};
        }
        shared.resetting = false;
        shared.blockGone = false;
        CHECK(shared.touchedWhileResetting.load() == 0, "no DLL call touched the resetting target");
        CHECK(shared.constructions.load() == built, "no reconnect during the pause");
        CHECK(waitFor([&]() { return shared.constructions.load() > built && armed(); }, 3000ms),
              "connected again after the pause, and armed again");
        CHECK(Clock::now() - ackedAt >= uc_log::host_rtt::announced_reset::printerPause,
              "not before the pause is over");
        CHECK(!reader.isPausedForReset(), "the pause is over");
        shared.feed(makeFrame(0));
        CHECK(waitFor([&]() { return hellos() == before + 2; }, 3000ms), "the log runs again");
    }
}

inline void lateAnswerDoesNotWriteNewBoot() {
    Scenario s;
    auto&    shared = s.shared;
    {   // armed by the first session, as the announced reset before it left the block
        std::scoped_lock<std::mutex> const lock{shared.mutex};
        shared.announce = {uc_log::host_rtt::announced_reset::magicValue, 0, 0, 0};
    }
    ReaderUnderTest             under{{.image = {.announcedReset = announceBlock}}};
    [[maybe_unused]] Reader&    reader    = *under.reader;
    [[maybe_unused]] Collected& collected = under.said;
    // a request the printer answers too late - it was busy (a halt it caught, a slow probe) and
    // the firmware's bounded wait ran out: the chip has reset already. The printer must not write
    // into the new boot: a cleared id there would hide its control block from every session
    {
        using namespace uc_log::host_rtt::announced_reset;
        auto const armed = [&]() {
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            return shared.announce[1] == hostArmed;
        };
        CHECK(waitFor(armed, 3000ms), "armed");
        std::size_t writesBefore{};
        {
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            writesBefore            = shared.writes.size();
            shared.gaveUpAfterReads = 1;
            shared.announce[2]      = 2;
        }
        CHECK(
          waitFor(
            [&]() { return collected.anyMessageContains("did it before the printer answered"); },
            3000ms),
          "told that the reset came first");
        {
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            using Write      = std::pair<std::uint32_t, std::uint32_t>;
            auto const after = std::ranges::subrange(shared.writes.begin()
                                                       + static_cast<std::ptrdiff_t>(writesBefore),
                                                     shared.writes.end());
            CHECK(std::ranges::find(after, Write{0x20000100U, 0U}) == after.end(),
                  "the new boot's control block keeps its id");
            CHECK(std::ranges::find_if(after,
                                       [](Write const& w) {
                                           return w.first
                                               == FakeTransport::Shared::announceAddress + 12;
                                       })
                    == after.end(),
                  "no ack into the new boot's block");
        }
        CHECK(!shared.blockGone.load(), "the block is still there for the next session");
        CHECK(waitFor(armed, 3000ms), "the next session arms the new boot's block");
    }
}

// The firmware's ack wait runs out WHILE the printer drains the rings - after the look that found the request still
// pending (a second core logging on during the announcing core's wait keeps a drain through a probe going past the
// ~0.5-1 s bound; the printer then cleared the id of the NEW boot's
// control block and acked into its block: "no RTT control block the probe can read", the boot passed unread). The
// look before the writes finds the request gone: nothing is written into the new boot, and that is said.
inline void answerAfterTheDrainDoesNotWriteNewBoot() {
    Scenario s;
    auto&    shared = s.shared;
    {
        std::scoped_lock<std::mutex> const lock{shared.mutex};
        shared.announce = {uc_log::host_rtt::announced_reset::magicValue, 0, 0, 0};
    }
    ReaderUnderTest             under{{.image = {.announcedReset = announceBlock}}};
    [[maybe_unused]] Reader&    reader    = *under.reader;
    [[maybe_unused]] Collected& collected = under.said;
    using namespace uc_log::host_rtt::announced_reset;
    auto const armed = [&]() {
        std::scoped_lock<std::mutex> const lock{shared.mutex};
        return shared.announce[1] == hostArmed;
    };
    CHECK(waitFor(armed, 3000ms), "armed");
    std::size_t writesBefore{};
    {
        std::scoped_lock<std::mutex> const lock{shared.mutex};
        writesBefore            = shared.writes.size();
        shared.gaveUpAfterReads = 2;   // the poll's read, the read before the drain: then the reset
        shared.announce[2]      = 2;
    }
    CHECK(
      waitFor([&]() { return collected.anyMessageContains("while the printer drained its rings"); },
              3000ms),
      "told that the reset came during the drain");
    {
        std::scoped_lock<std::mutex> const lock{shared.mutex};
        using Write = std::pair<std::uint32_t, std::uint32_t>;
        auto const after
          = std::ranges::subrange(shared.writes.begin() + static_cast<std::ptrdiff_t>(writesBefore),
                                  shared.writes.end());
        CHECK(std::ranges::find(after, Write{0x20000100U, 0U}) == after.end(),
              "the new boot's control block keeps its id");
        CHECK(std::ranges::find_if(after,
                                   [](Write const& w) {
                                       return w.first
                                           == FakeTransport::Shared::announceAddress + 12;
                                   })
                == after.end(),
              "no ack into the new boot's block");
    }
    CHECK(!collected.anyMessageContains("the target announced a reset: the probe stays off"),
          "not said as an answered reset");
    CHECK(waitFor(armed, 5000ms), "the next session arms the new boot's block");
}

// The firmware's wait for the ack runs out, the session ends as at a new boot ("did it before the printer
// answered") - but the boot behind the reset has not set up its control block yet: the old boot's block and rings are
// still in RAM, and the next session reads on in them. The record the session ended inside goes on there: its head,
// left unfinished in the decoder at the end, goes in front of the next session's first bytes (the same RTT epoch).
// Dropped, its tail came as "corrupted data" and the record - on a board a "N log records lost" row, 154 records
// with it - was lost unsaid.
inline void carriedAcrossAnnouncedReset(int              gaveUpAfterReads,
                                        std::string_view said) {
    Scenario                          s;
    auto&                             shared   = s.shared;
    constexpr std::uint32_t           block    = FakeTransport::Shared::ramBase;
    constexpr std::uint32_t           ringSize = 256;
    constexpr std::uint32_t           desc0    = block + 24;
    constexpr std::uint32_t           ring0    = block + 0x100;
    static constexpr std::uint32_t    epochAt  = block + 0xF0;
    auto const                        frame    = makeFrame(0);
    auto const                        fs       = static_cast<std::uint32_t>(frame.size());
    constexpr std::array<RingSpec, 1> ring{
      RingSpec{.buffer = ring0, .size = ringSize}
    };
    RamTarget target{shared, 0x100 + ringSize, ring};
    {
        std::scoped_lock<std::mutex> const lock{shared.mutex};
        shared.ramReadDelay = 0ms;
        shared.putRam(epochAt, 20);
        for(std::uint32_t i = 0; i != 2 * fs; ++i) { shared.ram[0x100 + i] = frame[i % fs]; }
        shared.putRam(desc0 + 12, fs + fs / 2);   // one record and the head of the next
        shared.putRam(desc0 + 16, 0);
        shared.announce = {uc_log::host_rtt::announced_reset::magicValue, 0, 0, 0};
    }
    Collected carried;
    auto      r = makeReader(carried,
                             {
                               .block = []() { return uc_log::printer::RttBlockInfo{block, 1}; },
                               .catalogText = "hello direct",
                               .image       = {.announcedReset = announceBlock, .rttEpoch = []() {
                                        return std::optional<std::uint32_t>{epochAt};
                                               }}
    });
    using namespace uc_log::host_rtt::announced_reset;
    auto const armed = [&]() {
        std::scoped_lock<std::mutex> const lock{shared.mutex};
        return shared.announce[1] == hostArmed;
    };
    CHECK(waitFor([&]() { return carried.anyEntryContains("hello direct"); }, 4000ms)
            && waitFor(armed, 3000ms),
          "the first record, armed");
    {
        std::scoped_lock<std::mutex> const lock{shared.mutex};
        shared.gaveUpAfterReads = gaveUpAfterReads;
        shared.announce[2]      = 2;
    }
    CHECK(waitFor([&]() { return carried.anyMessageContains(said); }, 3000ms),
          "the session ends as at a reset that came first");
    {   // the old boot's rest of the record: in its ring, which the next session reads on in (the epoch unchanged)
        std::scoped_lock<std::mutex> const lock{shared.mutex};
        shared.putRam(desc0 + 12, 2 * fs);
    }
    auto const records = [&]() {
        std::scoped_lock<std::mutex> const lock{carried.mutex};
        return std::ranges::count_if(carried.entries, [](auto const& e) {
            return e.find("hello direct") != std::string::npos;
        });
    };
    CHECK(waitFor([&]() { return records() >= 2; }, 4000ms),
          "the record the session ended inside is whole");
    bool const clean = !carried.anyErrorContains("corrupted data")
                    && !carried.anyErrorContains("damaged frame")
                    && !carried.anyMessageContains("unfinished line dropped");
    CHECK(clean, "nothing of it dropped");
    if(!clean || records() < 2) { carried.dump(); }
    r.reset();
}

// 1: the printer's first look finds the request pending, the one behind the drain does not; 2: the one behind the
// close for the pause does not (the O15 path)
inline void announcedResetCarriesUnfinishedRecord() {
    carriedAcrossAnnouncedReset(1, "did it before the printer answered");
    carriedAcrossAnnouncedReset(2, "did it while the printer drained its rings");
}

inline void lateArming() {
    Scenario s;
    auto&    shared = s.shared;
    {   // armed by the first session, as the announced reset before it left the block
        std::scoped_lock<std::mutex> const lock{shared.mutex};
        shared.announce = {uc_log::host_rtt::announced_reset::magicValue, 0, 0, 0};
    }
    ReaderUnderTest             under{{.image = {.announcedReset = announceBlock}}};
    [[maybe_unused]] Reader&    reader    = *under.reader;
    [[maybe_unused]] Collected& collected = under.said;
    CHECK(waitFor(
            [&]() {
                std::scoped_lock<std::mutex> const lock{shared.mutex};
                return shared.announce[1] == uc_log::host_rtt::announced_reset::hostArmed;
            },
            3000ms),
          "late arming: the first session arms the block");
    // a session that starts before the boot has set the block up (right after a flash, .data not
    // copied yet) looks for it again and arms it once it is there - in the same session, and a
    // request afterwards is served as usual (on the RP2040 a reset the printer does not know of
    // ends in the Rescue DP, so a session must never stay unarmed)
    {
        using namespace uc_log::host_rtt::announced_reset;
        {
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            shared.announce = {0, 0, 0, 0};
        }
        auto const sessions = reader.sessionCount();
        auto const notYet   = [&]() {
            std::scoped_lock<std::mutex> const lock{collected.mutex};
            return std::ranges::count_if(collected.tools, [](auto const& m) {
                return m.contains("announced resets: no block at");
            });
        };
        auto const notYetBefore = notYet();
        reader.resetJLink();
        CHECK(waitFor([&]() { return reader.sessionCount() > sessions; }, 3000ms),
              "a session starts without the block");
        auto const armed = [&]() {
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            return shared.announce[1] == hostArmed;
        };
        Clock::sleep_for(150ms);
        CHECK(!armed(), "nothing armed while the block is not there");
        CHECK(notYet() == notYetBefore + 1, "said once, not once per look");
        auto const session = reader.sessionCount();
        {
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            shared.announce = {magicValue, 0, 0, 0};
        }
        CHECK(waitFor(armed, 500ms), "armed once the block is set up");
        CHECK(reader.sessionCount() == session, "in the same session");
        CHECK(notYet() == notYetBefore + 1, "no further message");
        auto const built = shared.constructions.load();
        {
            // a watchdog left to run out: the request asks the printer to stay away 3 s
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            shared.announce[2] = (30U << 16) | 1U;
        }
        CHECK(waitFor([&]() { return shared.resetting.load(); }, 3000ms),
              "a request after the late arming is acked");
        auto const ackedAt = shared.ackedAt.load();
        CHECK(shared.announce[3] == ((30U << 16) | 1U), "the whole request word is the ack");
        CHECK(
          waitFor(
            [&]() { return collected.anyMessageContains("the probe stays off it for 3000 ms"); },
            3000ms),
          "the time the firmware asked for is told");
        Clock::sleep_for(1000ms);
        {
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            shared.announce = {magicValue, 0, 0, 0};
        }
        shared.resetting = false;
        shared.blockGone = false;
        CHECK(waitFor([&]() { return shared.constructions.load() > built && armed(); }, 5000ms),
              "and the session after the pause is armed again");
        CHECK(Clock::now() - ackedAt >= 3000ms, "not before the 3 s the firmware asked for");
    }
}

// SIGINT, SIGTERM and SIGHUP end a session alike (printer/StopSignals.hpp, which main blocks them with and polls): the
// signal waits, pending, until the main loop's poll takes it, main returns, and the reader on its way disarms the
// announced-reset block and closes the J-Link - so the firmware's next reset does not wait for an ack nobody sends.
// Before, SIGTERM and SIGHUP killed the printer outright: the block stayed armed, and the board's next reset waited
// long enough for a short watchdog to reset the chip instead.
inline void aStopSignalEndsTheSession() {
    // the three by name, not StopSignals::signals: a signal left out there must fail here
    for(int const signal : {SIGINT, SIGTERM, SIGHUP}) {
        Scenario s;
        auto&    shared = s.shared;
        {
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            shared.announce = {uc_log::host_rtt::announced_reset::magicValue, 0, 0, 0};
        }
        ReaderUnderTest under{{.image = {.announcedReset = announceBlock}}};
        auto const      armed = [&]() {
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            return shared.announce[1] == uc_log::host_rtt::announced_reset::hostArmed;
        };
        CHECK(waitFor(armed, 3000ms), "the session armed the block");
        uc_log::printer::StopSignals stop;
        CHECK(!stop.poll().has_value(), "nothing pending before the signal");
        CHECK(std::raise(signal) == 0,
              "raised");   // blocked: pending, not delivered - the process lives on
        auto const taken = stop.poll();
        CHECK(taken.has_value() && *taken == signal, "the main loop's poll takes the signal");
        under.reader.reset();   // main returns: the reader goes, its session ends
        {
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            CHECK(shared.announce[1] == 0U,
                  "the block disarmed: the firmware's next reset does not wait");
        }
        CHECK(under.said.anyToolContains("the session ends"), "the session's end said");
        CHECK(under.said.anyToolContains(fmt::format("stopped {}", FakeTransport::toolName)),
              "the probe closed, said by the transport's name");
    }
}

// the cases in their order (rtt_reader_tests.cpp runs every file's table; CMakeLists.txt CASES lists them)
inline constexpr std::array cases{
  uc_log::test::Case{                      "resetsAndFlashes",resetsAndFlashes                                                              },
  uc_log::test::Case{                "outsideResetStartsOver",        outsideResetStartsOver},
  uc_log::test::Case{                "answersFollowInTheWait",        answersFollowInTheWait},
  uc_log::test::Case{                 "epochFollowsInTheWait",         epochFollowsInTheWait},
  uc_log::test::Case{                        "announcedReset",                announcedReset},
  uc_log::test::Case{         "lateAnswerDoesNotWriteNewBoot", lateAnswerDoesNotWriteNewBoot},
  uc_log::test::Case{"answerAfterTheDrainDoesNotWriteNewBoot",
                     answerAfterTheDrainDoesNotWriteNewBoot                                 },
  uc_log::test::Case{ "announcedResetCarriesUnfinishedRecord",
                     announcedResetCarriesUnfinishedRecord                                  },
  uc_log::test::Case{                            "lateArming",                    lateArming},
  uc_log::test::Case{             "aStopSignalEndsTheSession",     aStopSignalEndsTheSession},
};

}   // namespace uc_log_test_rtt_reader::resets
