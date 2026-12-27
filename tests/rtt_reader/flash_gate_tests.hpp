#pragma once

// rtt_reader tests: the flash-ready gate and the firmware check: the flash read only while mapped, resets in the check.
// Included only by rtt_reader_tests.cpp (one binary for every rtt_reader case); the fake J-Link and the shared pieces:
// support/FakeJLink.hpp.
#include "support/Check.hpp"
#include "support/FakeJLink.hpp"

#include <array>

namespace uc_log_test_rtt_reader::flash_gate {

// The firmware check reads the flash only while it is mapped (--flash_ready_signature): an unannounced reset lands
// the boot ROM in its plain-SPI loop, and an XIP read then hangs it (the boot ROM stall). The session start's read
// waits for the chip's words (here: SSI CTRLR0.TMOD EEPROM_READ), then reads; never mapped, it fails without
// touching the flash.
inline void flashReadyWaitsForMapping() {
    Scenario                    s;
    auto&                       shared = s.shared;
    FlashGate                   gate{shared};
    [[maybe_unused]] Collected& flashCheck = gate.flashCheck;
    [[maybe_unused]] auto const put
      = [&](std::uint32_t address, std::uint32_t v) { gate.put(address, v); };
    [[maybe_unused]] auto const ssi = [&](std::uint32_t v) { gate.ssi(v); };
    [[maybe_unused]] auto const start
      = [&](std::vector<std::byte>& got, std::atomic<int>& results, std::atomic<bool>& readOk) {
            return gate.start(got, results, readOk);
        };
    {
        put(FakeTransport::Shared::ssiWord + 4, 1);   // SSIENR: enabled
        ssi(0x0007'0000);   // the ROM's plain SPI transfer: SPI_FRF 0, DFS_32 7, TMOD 0
        shared.romHung    = false;
        shared.flashReads = 0;
        std::vector<std::byte> got;
        std::atomic<int>       results{0};
        std::atomic<bool>      readOk{false};
        auto                   r = start(got, results, readOk);
        Clock::sleep_for(600ms);
        CHECK(shared.flashReads.load() == 0 && results.load() == 0,
              "flash ready: no read while the boot ROM drives the flash, the check waits");
        ssi(0x005f'0300);   // boot2's XIP: SPI_FRF QUAD, DFS_32 31, TMOD EEPROM_READ
        bool const checked = waitFor([&]() { return results.load() >= 1; }, 8000ms);
        CHECK(checked, "flash ready: the check reads once mapped");
        if(!checked) { flashCheck.dump(); }
        CHECK(readOk.load() && !got.empty() && got[0] == std::byte{0x5a} && !shared.romHung.load(),
              "flash ready: the read sees the flash, the boot ROM never saw an XIP access");
    }
}

inline void flashNeverMapped() {
    Scenario                    s;
    auto&                       shared = s.shared;
    FlashGate                   gate{shared};
    [[maybe_unused]] Collected& flashCheck = gate.flashCheck;
    [[maybe_unused]] auto const put
      = [&](std::uint32_t address, std::uint32_t v) { gate.put(address, v); };
    [[maybe_unused]] auto const ssi = [&](std::uint32_t v) { gate.ssi(v); };
    [[maybe_unused]] auto const start
      = [&](std::vector<std::byte>& got, std::atomic<int>& results, std::atomic<bool>& readOk) {
            return gate.start(got, results, readOk);
        };
    {
        put(FakeTransport::Shared::ssiWord + 4,
            0);   // SSIENR 0: not mapped, though TMOD says so
        ssi(0x005f'0300);
        shared.romHung    = false;
        shared.flashReads = 0;
        std::vector<std::byte> got;
        std::atomic<int>       results{0};
        std::atomic<bool>      readOk{true};
        auto                   r = start(got, results, readOk);
        CHECK(waitFor([&]() { return results.load() >= 1; }, 6000ms),
              "flash ready: a check that waited ends");
        CHECK(waitFor(
                [&]() {
                    return !readOk.load() && flashCheck.anyToolContains("the flash is not mapped");
                },
                3000ms),
              "flash ready: never mapped - said");
        Clock::sleep_for(4000ms);   // the session reads its rings' names now (in flash)
        CHECK(shared.flashReads.load() == 0 && !shared.romHung.load(),
              "flash ready: never mapped - no flash read, the ring names' neither");
    }
}

// The rings' names lie in flash, and a session asks for them while the firmware is in its start-up, where it may write
// its own flash: a read under way then can hang the flash interface for good. They come from the image the printer has;
// the target's flash is read only for a name that is not in it.
inline void namesFromTheImage() {
    Scenario  s;
    auto&     shared = s.shared;
    FlashGate gate{shared};
    for(bool const held : {true, false}) {
        gate.put(FakeTransport::Shared::ssiWord + 4, 1);
        gate.ssi(0x005f'0300);   // mapped: the gate alone would let the read through
        shared.flashReads = 0;
        std::atomic<int>           asked{0};
        std::atomic<std::uint32_t> askedAt{0};
        auto const                 constants
          = [&](std::uint32_t address, std::size_t) -> std::optional<std::vector<std::byte>> {
            askedAt = address;
            ++asked;
            if(!held) { return std::nullopt; }
            return std::vector{std::byte{'l'},
                               std::byte{'o'},
                               std::byte{'g'}};   // the image ends there
        };
        auto r = makeReader(
          gate.flashCheck,
          {.block
           = []() { return uc_log::printer::RttBlockInfo{FakeTransport::Shared::ramBase, 1}; },
           .catalogText = "hello direct",
           .image       = {.constants = constants},
           .options     = {.flashReady = {{FakeTransport::Shared::ssiWord, 0x300, 0x300}}}});
        CHECK(waitFor([&]() { return asked.load() >= 1; }, 6000ms), "names: the image is asked");
        CHECK(askedAt.load() == FakeTransport::Shared::flashBase + 0x200, "names: for the ring's");
        Clock::sleep_for(2000ms);
        if(held) {
            CHECK(shared.flashReads.load() == 0, "names: the image has them - no flash read");
        } else {
            CHECK(shared.flashReads.load() >= 1, "names: not in the image - read from the target");
        }
        r.reset();
    }
}

inline void resetInTheCheck() {
    Scenario                    s;
    auto&                       shared = s.shared;
    FlashGate                   gate{shared};
    [[maybe_unused]] Collected& flashCheck = gate.flashCheck;
    [[maybe_unused]] auto const put
      = [&](std::uint32_t address, std::uint32_t v) { gate.put(address, v); };
    [[maybe_unused]] auto const ssi = [&](std::uint32_t v) { gate.ssi(v); };
    [[maybe_unused]] auto const start
      = [&](std::vector<std::byte>& got, std::atomic<int>& results, std::atomic<bool>& readOk) {
            return gate.start(got, results, readOk);
        };
    {   // a core-0-only reset in the middle of the check: the words still say "mapped" (the SSI keeps boot2's setup),
        // S_RESET_ST says it - the read it fell into is dropped, no XIP read after it
        put(FakeTransport::Shared::ssiWord + 4, 1);
        ssi(0x005f'0300);
        shared.flashReads           = 0;
        shared.resetAfterFlashReads = 1;
        std::atomic<int> okReads{0};
        std::atomic<int> done{0};
        std::atomic<int> readsAtEnd{-1};
        {
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            shared.connected = false;
        }
        auto const sessionStart = [&](uc_log::printer::DirectMemoryRead const& read,
                                      uc_log::printer::LeaveCheck const&) {
            if(done.load() != 0) { return; }
            for(int i = 0; i != 4; ++i) {
                std::vector<std::byte> b(16);
                if(read(FakeTransport::Shared::flashBase + 0x1000U * static_cast<std::uint32_t>(i),
                        b))
                {
                    ++okReads;
                }
            }
            readsAtEnd = shared.flashReads.load();
            ++done;
        };
        auto r = makeReader(
          flashCheck,
          {
            .block
            = []() { return uc_log::printer::RttBlockInfo{FakeTransport::Shared::ramBase, 1}; },
            .catalogText = "hello direct",
            .image       = {.announcedReset = announceBlock, .onSessionStart = sessionStart},
            .options     = {.flashReady = {{FakeTransport::Shared::ssiWord, 0x300, 0x300}}}
        });
        {
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            shared.announce  = {uc_log::host_rtt::announced_reset::magicValue, 0, 0, 0};
            shared.connected = true;
        }
        CHECK(waitFor([&]() { return done.load() >= 1; }, 6000ms),
              "reset in the check: the check ends");
        CHECK(okReads.load() == 0 && readsAtEnd.load() == 1,
              "reset in the check: the read it hit dropped, no XIP read after it");
        shared.resetAfterFlashReads = -1;
        r.reset();
    }
}

inline void resetBeforeTheCheck() {
    Scenario                    s;
    auto&                       shared = s.shared;
    FlashGate                   gate{shared};
    [[maybe_unused]] Collected& flashCheck = gate.flashCheck;
    [[maybe_unused]] auto const put
      = [&](std::uint32_t address, std::uint32_t v) { gate.put(address, v); };
    [[maybe_unused]] auto const ssi = [&](std::uint32_t v) { gate.ssi(v); };
    [[maybe_unused]] auto const start
      = [&](std::vector<std::byte>& got, std::atomic<int>& results, std::atomic<bool>& readOk) {
            return gate.start(got, results, readOk);
        };
    {   // a reset before the check's first read: that read is not made at all
        // the flash mapped (SSIENR 1, boot2's XIP), as the case before this one left it when they were one
        put(FakeTransport::Shared::ssiWord + 4, 1);
        ssi(0x005f'0300);
        shared.flashReads = 0;
        std::atomic<int> readsAtEnd{-1};
        {
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            shared.connected = false;
        }
        auto const sessionStart
          = [&](uc_log::printer::DirectMemoryRead const& read, uc_log::printer::LeaveCheck const&) {
                if(readsAtEnd.load() >= 0) { return; }
                shared.coreWasReset = true;   // the reset lands right before the check reads
                std::vector<std::byte> b(16);
                static_cast<void>(read(FakeTransport::Shared::flashBase, b));
                readsAtEnd = shared.flashReads.load();
            };
        auto r = makeReader(
          flashCheck,
          {.block
           = []() { return uc_log::printer::RttBlockInfo{FakeTransport::Shared::ramBase, 1}; },
           .catalogText = "hello direct",
           .image       = {.onSessionStart = sessionStart},
           .options     = {.flashReady = {{FakeTransport::Shared::ssiWord, 0x300, 0x300}}}});
        {
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            shared.connected = true;
        }
        CHECK(waitFor([&]() { return readsAtEnd.load() >= 0; }, 6000ms) && readsAtEnd.load() == 0,
              "reset before the check: no XIP read at all");
        r.reset();
    }
}

inline void armedAfterFlashReads() {
    Scenario                    s;
    auto&                       shared = s.shared;
    FlashGate                   gate{shared};
    [[maybe_unused]] Collected& flashCheck = gate.flashCheck;
    [[maybe_unused]] auto const put
      = [&](std::uint32_t address, std::uint32_t v) { gate.put(address, v); };
    [[maybe_unused]] auto const ssi = [&](std::uint32_t v) { gate.ssi(v); };
    [[maybe_unused]] auto const start
      = [&](std::vector<std::byte>& got, std::atomic<int>& results, std::atomic<bool>& readOk) {
            return gate.start(got, results, readOk);
        };
    {   // the announce block is armed only after the session start's flash reads (an announced reset waits for them)
        // the flash mapped (SSIENR 1, boot2's XIP), as the case before this one left it when they were one
        put(FakeTransport::Shared::ssiWord + 4, 1);
        ssi(0x005f'0300);
        shared.flashReads      = 0;
        shared.flashReadsAtArm = -1;
        std::atomic<int> done{0};
        {
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            shared.connected = false;
            shared.announce  = {uc_log::host_rtt::announced_reset::magicValue, 0, 0, 0};
        }
        auto const sessionStart
          = [&](uc_log::printer::DirectMemoryRead const& read, uc_log::printer::LeaveCheck const&) {
                std::vector<std::byte> b(16);
                static_cast<void>(read(FakeTransport::Shared::flashBase, b));
                static_cast<void>(read(FakeTransport::Shared::flashBase + 0x1000, b));
                ++done;
            };
        auto r = makeReader(
          flashCheck,
          {
            .block
            = []() { return uc_log::printer::RttBlockInfo{FakeTransport::Shared::ramBase, 1}; },
            .catalogText = "hello direct",
            .image       = {.announcedReset = announceBlock, .onSessionStart = sessionStart},
            .options     = {.flashReady = {{FakeTransport::Shared::ssiWord, 0x300, 0x300}}}
        });
        {
            std::scoped_lock<std::mutex> const lock{shared.mutex};
            shared.connected = true;
        }
        CHECK(waitFor([&]() { return shared.flashReadsAtArm.load() >= 0; }, 6000ms),
              "armed: the block is armed");
        CHECK(shared.flashReadsAtArm.load() >= 2,
              "armed: only after the session start's two flash reads");
        r.reset();
    }
}

inline void flashWindowGate() {
    Scenario                    s;
    auto&                       shared = s.shared;
    FlashGate                   gate{shared};
    [[maybe_unused]] Collected& flashCheck = gate.flashCheck;
    [[maybe_unused]] auto const put
      = [&](std::uint32_t address, std::uint32_t v) { gate.put(address, v); };
    [[maybe_unused]] auto const ssi = [&](std::uint32_t v) { gate.ssi(v); };
    [[maybe_unused]] auto const start
      = [&](std::vector<std::byte>& got, std::atomic<int>& results, std::atomic<bool>& readOk) {
            return gate.start(got, results, readOk);
        };
    {                       // a control-socket read in the flash window goes through the same gate
        ssi(0x0007'0000);   // the boot ROM drives the flash
        shared.flashReads = 0;
        shared.romHung    = false;
        auto r            = makeReader(
          flashCheck,
          {
            .block
            = []() { return uc_log::printer::RttBlockInfo{FakeTransport::Shared::ramBase, 1}; },
            .catalogText = "hello direct",
            .options = {.flashReady = {{FakeTransport::Shared::ssiWord, 0x300, 0x300}},
                    .flashWindow
                        = std::pair<std::uint32_t, std::uint32_t>{FakeTransport::Shared::flashBase,
                                                                  0x10'0000}}
        });
        std::array<uc_log::printer::TargetOp, 1> const flashOp{
          uc_log::printer::target_op::Read{FakeTransport::Shared::flashBase + 0x40, 16}
        };
        auto const refused = r->accessTarget(flashOp, 8000ms);
        CHECK(!refused.has_value() && shared.flashReads.load() == 0 && !shared.romHung.load(),
              "window: not read while the boot ROM drives the flash");
        std::array<uc_log::printer::TargetOp, 1> const ramOp{
          uc_log::printer::target_op::Read{FakeTransport::Shared::ramBase, 16}
        };
        CHECK(r->accessTarget(ramOp, 4000ms).has_value(), "window: RAM is read as before");
        ssi(0x005f'0300);
        CHECK(r->accessTarget(flashOp, 8000ms).has_value() && shared.flashReads.load() == 1,
              "window: read once mapped");
        r.reset();
    }
}

// A flash asked for while the session start's check reads another image does not wait for its end: the reader tells
// the check to leave, begins no session on what it did not find out, and flashes. The gate's re-check the same, and
// the wait for a flash that is not mapped.
inline void flashLeavesTheCheck() {
    Scenario          s;
    auto&             shared = s.shared;
    FlashGate         gate{shared};
    Collected&        said = gate.flashCheck;
    std::atomic<int>  checks{0};
    std::atomic<bool> inCheck{false};
    std::atomic<bool> inGate{false};
    std::atomic<bool> gateLong{false};
    std::atomic<int>  gateAskedFirst{0};   // the gate, while the first check is the last one made
    // a check that goes on until something waits for the reader (bounded: a reader that never says so fails the case)
    auto const untilLeft = [](uc_log::printer::LeaveCheck const& leave, std::atomic<bool>& in) {
        in               = true;
        auto const until = Clock::now() + 30s;
        while(!leave() && Clock::now() < until) { Clock::sleep_for(5ms); }
        in = false;
    };
    auto r = makeReader(
      said,
      {
        .block = []() { return uc_log::printer::RttBlockInfo{FakeTransport::Shared::ramBase, 1}; },
        .catalogText = "hello direct",
        .image       = {.decodeGate =
                          [&](uc_log::printer::DirectMemoryRead const&,
                       uc_log::printer::LeaveCheck const& leave) {
                        if(checks == 1) { ++gateAskedFirst; }
                        if(gateLong) { untilLeft(leave, inGate); }
                        return !gateLong;
                          }, .onSessionStart =
                          [&](uc_log::printer::DirectMemoryRead const&,
                       uc_log::printer::LeaveCheck const& leave) {
                        // the session the flash leaves behind has the build's image: a short check
                        if(++checks == 1) { untilLeft(leave, inCheck); }
                          }}
    });
    CHECK(waitFor([&] { return inCheck.load(); }, 4000ms), "leave: the check runs");
    Clock::sleep_for(300ms);
    CHECK(inCheck.load() && shared.flashes.load() == 0, "leave: and goes on while nothing waits");
    auto const sessions = r->sessionCount();
    auto       start    = Clock::now();
    auto const flashed  = r->flashAndWait(20s);
    CHECK(flashed.has_value() && shared.flashes.load() == 1 && Clock::now() - start < 10s,
          "leave: a flash asked for in the check is made at once");
    CHECK(r->sessionCount() == sessions + 1,
          "leave: the check that was left began no session, the one behind the flash did");
    CHECK(
      gateAskedFirst == 0 && !said.anyMessageContains("not decoding"),
      "leave: nothing is concluded from a check that was left: the gate not asked, nothing said");
    // the gate closed behind a session start: its long check is left for a flash as well
    gateLong = true;
    r->resetTarget();
    CHECK(waitFor([&] { return inGate.load(); }, 8000ms), "leave: the gate's check runs");
    auto const before = shared.flashes.load();
    start             = Clock::now();
    r->flash();
    CHECK(waitFor([&] { return shared.flashes.load() > before; }, 10s)
            && Clock::now() - start < 10s,
          "leave: a flash asked for in the gate's check is made at once");
    gateLong = false;
    r.reset();
}

inline void stopLeavesTheCheck() {
    Scenario          s;
    FlashGate         gate{s.shared};
    std::atomic<bool> inCheck{false};
    auto              r = makeReader(
      gate.flashCheck,
      {.block = []() { return uc_log::printer::RttBlockInfo{FakeTransport::Shared::ramBase, 1}; },
       .catalogText = "hello direct",
       .image       = {.onSessionStart = [&](uc_log::printer::DirectMemoryRead const&,
                                             uc_log::printer::LeaveCheck const& leave) {
           inCheck          = true;
           auto const until = Clock::now() + 30s;
           while(!leave() && Clock::now() < until) { Clock::sleep_for(5ms); }
       }}});
    CHECK(waitFor([&] { return inCheck.load(); }, 4000ms), "leave: the check runs");
    auto const start = Clock::now();
    r.reset();
    CHECK(Clock::now() - start < 10s, "leave: the printer's stop does not wait for the check");
}

// The gate closed by a short check; its re-check then goes on for long - left for a flash too.
inline void flashLeavesTheRecheck() {
    Scenario          s;
    auto&             shared = s.shared;
    FlashGate         gate{shared};
    std::atomic<int>  asked{0};
    std::atomic<bool> inRecheck{false};
    auto              r = makeReader(
      gate.flashCheck,
      {.block = []() { return uc_log::printer::RttBlockInfo{FakeTransport::Shared::ramBase, 1}; },
       .catalogText = "hello direct",
       .image       = {.decodeGate = [&](uc_log::printer::DirectMemoryRead const&,
                                         uc_log::printer::LeaveCheck const& leave) {
           if(shared.flashes != 0) { return true; }
           if(++asked != 2) { return false; }
           inRecheck        = true;
           auto const until = Clock::now() + 30s;
           while(!leave() && Clock::now() < until) { Clock::sleep_for(5ms); }
           return false;
       }}});
    CHECK(waitFor([&] { return inRecheck.load(); }, 8000ms), "leave: the gate looks again");
    auto const start = Clock::now();
    r->flash();
    CHECK(waitFor([&] { return shared.flashes.load() != 0; }, 10s) && Clock::now() - start < 10s,
          "leave: a flash asked for in the gate's re-check is made at once");
    r.reset();
}

inline void waitForTheFlashLeft(bool byTheGate) {
    Scenario  s;
    auto&     shared = s.shared;
    FlashGate gate{shared};
    gate.put(FakeTransport::Shared::ssiWord + 4,
             0);   // not mapped: the first read waits 3 s for it
    gate.ssi(0x005f'0300);
    std::atomic<bool>         reading{false};
    std::atomic<std::int64_t> tookMs{-1};
    auto const                timed = [&](uc_log::printer::DirectMemoryRead const& read) {
        if(tookMs.load() >= 0) { return; }
        std::vector<std::byte> b(16);
        auto const             start = Clock::now();
        reading                      = true;
        static_cast<void>(read(FakeTransport::Shared::flashBase, b));
        tookMs
          = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    };
    auto r = makeReader(
      gate.flashCheck,
      {
        .block = []() { return uc_log::printer::RttBlockInfo{FakeTransport::Shared::ramBase, 1}; },
        .catalogText = "hello direct",
        .image       = {
                       .decodeGate =
            [&](uc_log::printer::DirectMemoryRead const& read, uc_log::printer::LeaveCheck const&) {
                if(byTheGate) { timed(read); }
                return true;
            }, .onSessionStart =
            [&](uc_log::printer::DirectMemoryRead const& read, uc_log::printer::LeaveCheck const&) {
                if(!byTheGate) { timed(read); }
            }},
        .options = {.flashReady = {{FakeTransport::Shared::ssiWord, 0x300, 0x300},
                                   {FakeTransport::Shared::ssiWord + 4, 0x1, 0x1}}}
    });
    CHECK(waitFor([&] { return reading.load(); }, 4000ms), "leave: the read waits for the flash");
    r->flash();
    CHECK(waitFor([&] { return tookMs.load() >= 0; }, 8000ms) && tookMs.load() < 2000,
          "leave: a flash asked for ends the wait for the flash interface");
    CHECK(!gate.flashCheck.anyToolContains("the flash is not mapped"),
          "leave: and nothing is said of a flash that was not waited for");
    gate.put(FakeTransport::Shared::ssiWord + 4, 1);
    r.reset();
}

inline void flashLeavesTheWaitForTheFlash() {
    waitForTheFlashLeft(false);
    waitForTheFlashLeft(true);
}

// Whose files a session has is known once its check is through: the strings are asked for behind it and the gate, not
// before. And a download that went through is told before the check behind it, one that failed is not.
inline void stringsBehindTheCheck() {
    Scenario                 s;
    auto&                    shared = s.shared;
    FlashGate                gate{shared};
    std::mutex               orderMutex;
    std::vector<std::string> order;
    auto const               add = [&](std::string_view what) {
        std::scoped_lock<std::mutex> const lock{orderMutex};
        order.emplace_back(what);
    };
    auto const taken = [&] {
        std::scoped_lock<std::mutex> const lock{orderMutex};
        return std::exchange(order, {});
    };
    std::atomic<bool> open{true};
    auto              r = makeReader(
      gate.flashCheck,
      {
        .block = []() { return uc_log::printer::RttBlockInfo{FakeTransport::Shared::ramBase, 1}; },
        .catalogText = "hello direct",
        .onCatalog   = [&] { add("strings"); },
        .image
        = {.downloaded = [&] { add("downloaded"); },
                       .decodeGate =
             [&](uc_log::printer::DirectMemoryRead const&, uc_log::printer::LeaveCheck const&) {
                 add("gate");
                 return open.load();
             }, .onSessionStart = [&](uc_log::printer::DirectMemoryRead const&,
                       uc_log::printer::LeaveCheck const&) { add("check"); }}
    });
    CHECK(waitFor([&] { return r->sessionCount() == 1; }, 4000ms), "a session starts");
    using Order = std::vector<std::string>;
    CHECK((taken() == Order{"check", "gate", "strings"}), "the check, the gate, then the strings");
    CHECK(r->flashAndWait(20s).has_value(), "a flash");
    CHECK((taken() == Order{"downloaded", "check", "gate", "strings"}), "told before the check");
    shared.flashFailures = 100;
    CHECK(!r->flashAndWait(20s).has_value(), "a flash that fails");
    CHECK(!std::ranges::contains(taken(), std::string{"downloaded"}), "is not told");
    shared.flashFailures = 0;
    r.reset();
    static_cast<void>(taken());
}

// the cases in their order (rtt_reader_tests.cpp runs every file's table; CMakeLists.txt CASES lists them)
inline constexpr std::array cases{
  uc_log::test::Case{    "flashReadyWaitsForMapping",     flashReadyWaitsForMapping},
  uc_log::test::Case{             "flashNeverMapped",              flashNeverMapped},
  uc_log::test::Case{            "namesFromTheImage",             namesFromTheImage},
  uc_log::test::Case{              "resetInTheCheck",               resetInTheCheck},
  uc_log::test::Case{          "resetBeforeTheCheck",           resetBeforeTheCheck},
  uc_log::test::Case{         "armedAfterFlashReads",          armedAfterFlashReads},
  uc_log::test::Case{              "flashWindowGate",               flashWindowGate},
  uc_log::test::Case{          "flashLeavesTheCheck",           flashLeavesTheCheck},
  uc_log::test::Case{        "flashLeavesTheRecheck",         flashLeavesTheRecheck},
  uc_log::test::Case{           "stopLeavesTheCheck",            stopLeavesTheCheck},
  uc_log::test::Case{"flashLeavesTheWaitForTheFlash", flashLeavesTheWaitForTheFlash},
  uc_log::test::Case{        "stringsBehindTheCheck",         stringsBehindTheCheck},
};

}   // namespace uc_log_test_rtt_reader::flash_gate
