// Unit test for uc_log::printer::RttChannel: frame decode, partial frames, garbage
// resync (timeout + size cap), halt gating, single-compaction drain.
#include "remote_fmt/catalog.hpp"
#include "remote_fmt/wire.hpp"
#include "support/Check.hpp"
#include "uc_log/detail/Lifetimebound.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/RttChannel.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using uc_log::printer::RttChannel;

// fmt's locale and unicode settings must match the compiled fmt library (see uc_log's CMakeLists.txt)
static_assert(FMT_USE_LOCALE == 1,
              "FMT_USE_LOCALE must match the compiled fmt library");
static_assert(FMT_UNICODE == 1,
              "FMT_UNICODE must match the compiled fmt library");

static constexpr std::byte start = remote_fmt::protocol::startMarker;   // an unchecked frame
static constexpr std::byte end   = remote_fmt::protocol::endMarker;

namespace {

// one cataloged frame with no arguments: marker, the 2-byte catalog id, end marker
std::vector<std::byte> makeFrame(std::uint8_t catalogId) {
    return {start, std::byte{catalogId}, std::byte{0}, end};
}

// The start of a frame of catalog id 2 ("stuck {}" with one string argument) whose string says it is `length` bytes
// long: the parser waits for them.
std::vector<std::byte> stuckStart(std::uint8_t length) {
    return {start, std::byte{2}, std::byte{0}, std::byte{length}};
}

struct Sink {
    std::vector<std::string> messages;
    std::vector<std::string> errors;

    auto printF() UC_LOG_LIFETIMEBOUND {
        return [this](std::size_t, std::string_view msg, std::optional<remote_fmt::catalog_id>) {
            messages.emplace_back(msg);
        };
    }

    auto errorF() UC_LOG_LIFETIMEBOUND {
        return [this](std::string_view msg) { errors.emplace_back(msg); };
    }
};

bool drain(RttChannel& ch,
           Sink&       sink,
           bool        haltedRecently = false,
           bool        moreToCome     = false,
           bool        ended          = false) {
    std::unordered_map<std::uint16_t, std::string> const catalog{
      {0,     "hello\x1e"},
      {1,     "world\x1e"},
      {2, "stuck {}\x1es"},
      {3, "bad {:d}\x1es"}, // a string is no number: the host cannot render it
    };
    return ch.drain(sink.printF(), 0, catalog, sink.errorF(), haltedRecently, moreToCome, ended);
}

}   // namespace

int main() {
    // the frame timeout on the virtual clock: it passes only where a test sleeps
    uc_log::printer::VirtualTime const virtualTime;
    // 0: a locale-specific spec formats (the decode path of a replacement field such as {:LF})
    CHECK(fmt::format(fmt::runtime("{:LF}"), 1.5) == "1.500000", "a {:L} spec formats");

    // 1: single frame decodes, buffer fully consumed
    {
        RttChannel ch;
        Sink       sink;
        ch.append(makeFrame(0));
        CHECK(drain(ch, sink), "frame decoded");
        CHECK(sink.messages.size() == 1 && sink.messages[0] == "hello", "message content");
        CHECK(ch.buffer.empty(), "buffer consumed");
    }

    // 2: two frames + partial third in one drain; completing the third decodes it
    {
        RttChannel ch;
        Sink       sink;
        auto       data = makeFrame(0);
        auto const f2   = makeFrame(1);
        data.insert(data.end(), f2.begin(), f2.end());
        auto const f3 = makeFrame(0);
        data.insert(data.end(), f3.begin(), f3.end() - 1);   // partial
        ch.append(data);
        drain(ch, sink);
        CHECK(sink.messages.size() == 2, "two complete frames decoded");
        CHECK(ch.buffer.size() == f3.size() - 1, "partial frame retained");
        ch.append(std::vector<std::byte>{end});
        drain(ch, sink);
        CHECK(sink.messages.size() == 3 && sink.messages[2] == "hello", "completed frame decoded");
    }

    // 3: byte-by-byte feeding
    {
        RttChannel ch;
        Sink       sink;
        for(auto const b : makeFrame(1)) {
            ch.append(std::vector<std::byte>{b});
            drain(ch, sink);
        }
        CHECK(sink.messages.size() == 1 && sink.messages[0] == "world", "byte-wise decode");
    }

    // 4: pure garbage without markers is discarded and reported
    {
        RttChannel ch;
        Sink       sink;
        ch.append(std::vector<std::byte>(1000, std::byte{0x11}));
        drain(ch, sink);
        CHECK(sink.messages.empty(), "no message from garbage");
        CHECK(ch.buffer.empty(), "garbage discarded");
        CHECK(!sink.errors.empty(), "garbage reported");
    }

    // 5: stuck frame resyncs after the timeout, but not while halted recently
    {
        RttChannel ch;
        Sink       sink;
        // a valid start and a known id, but the string's bytes never all arrive, so the parser keeps waiting
        auto stuck = stuckStart(120);
        stuck.insert(stuck.end(), 100, std::byte{0x00});
        ch.append(stuck);
        drain(ch, sink);
        CHECK(!ch.buffer.empty(), "incomplete frame retained before timeout");

        uc_log::printer::Clock::sleep_for(RttChannel::frameTimeout + 20ms);
        drain(ch, sink, true);   // halted: no resync
        CHECK(!ch.buffer.empty(), "halt gate blocks timeout resync");

        drain(ch, sink, false);
        CHECK(ch.buffer.empty(), "timeout resync dropped the stuck frame");
        auto valid = makeFrame(1);
        ch.append(valid);
        drain(ch, sink);
        CHECK(!sink.messages.empty() && sink.messages.back() == "world",
              "decodes normally after resync");
    }

    // 6: size cap resyncs immediately, even right after a halt
    {
        RttChannel ch;
        Sink       sink;
        // a string length of 2^32 - 1 (LEB128): longer than the cap
        std::vector<std::byte> huge{start,
                                    std::byte{2},
                                    std::byte{0},
                                    std::byte{0xFF},
                                    std::byte{0xFF},
                                    std::byte{0xFF},
                                    std::byte{0xFF},
                                    std::byte{0x0F}};
        huge.insert(huge.end(), RttChannel::maxBufferSize + 1000, std::byte{0x00});
        // valid frame after the garbage: the resync must land on its start marker
        auto const valid = makeFrame(0);
        huge.insert(huge.end(), valid.begin(), valid.end());
        ch.append(huge);
        drain(ch, sink, true);   // even a recent halt must not defer the cap
        drain(ch, sink, true);
        CHECK(sink.messages.size() == 1 && sink.messages[0] == "hello",
              "cap resync recovered the trailing valid frame");
        CHECK(ch.buffer.empty(), "buffer drained after cap resync");
    }

    // 7: a ring's worth of stale stuck frames (a target that restarted without a reset while the
    // DLL read) is dropped in one resync after one timeout, not one frame per timeout
    {
        RttChannel             ch;
        Sink                   sink;
        std::vector<std::byte> stale;
        for(int i = 0; i != 200; ++i) {
            auto const stuck = stuckStart(50);
            stale.insert(stale.end(), stuck.begin(), stuck.end());
            stale.insert(stale.end(), 8, std::byte{0x00});
        }
        auto const valid = makeFrame(1);
        stale.insert(stale.end(), valid.begin(), valid.end());
        ch.append(stale);
        drain(ch, sink);
        CHECK(sink.messages.empty(), "stale frames block before the timeout");
        uc_log::printer::Clock::sleep_for(RttChannel::frameTimeout + 20ms);
        drain(ch, sink);
        CHECK(sink.messages.size() == 1 && sink.messages[0] == "world",
              "one timeout resyncs through all stale frames to the valid one");
        CHECK(ch.buffer.empty(), "nothing left after the bulk resync");
        std::size_t resyncs{};
        for(auto const& e : sink.errors) {
            if(e.contains("resync")) { ++resyncs; }
        }
        CHECK(resyncs == 1, "one resync message for the whole stall");

        // the last frame start may still be arriving: kept for its own timeout
        RttChannel             tail;
        Sink                   tailSink;
        std::vector<std::byte> two{stale.begin(), std::next(stale.begin(), 24)};
        tail.append(two);
        drain(tail, tailSink);
        uc_log::printer::Clock::sleep_for(RttChannel::frameTimeout + 20ms);
        drain(tail, tailSink);
        CHECK(tail.buffer.size() == 12, "the last frame start is kept after a bulk resync");
    }

    // A frame's age counts from the arrival of its first bytes, not from the channel's last drain: a reader whose
    // passes come further apart than the timeout (a slow probe link) hands over the head of a record a block cut,
    // and its tail one pass later - nothing of it is stuck.
    {
        RttChannel ch;
        Sink       sink;
        drain(ch, sink);   // empty: the channel's clock stands here
        uc_log::printer::Clock::sleep_for(3 * RttChannel::frameTimeout);
        auto const             frame = makeFrame(1);
        std::vector<std::byte> head{frame.begin(), std::next(frame.begin(), 3)};
        std::vector<std::byte> tail{std::next(frame.begin(), 3), frame.end()};
        ch.append(head);
        drain(ch, sink);
        CHECK(ch.buffer.size() == 3 && sink.errors.empty(),
              "a partial frame that arrives 300 ms after the last drain is not stuck on arrival");
        // the next pass, more than a timeout later, brings the rest with it
        uc_log::printer::Clock::sleep_for(RttChannel::frameTimeout + 20ms);
        ch.append(tail);
        drain(ch, sink);
        CHECK(
          sink.messages.size() == 1 && sink.messages[0] == "world" && sink.errors.empty()
            && ch.buffer.empty(),
          "its rest, a timeout later in the same read, completes it: no resync, nothing removed");
        // a head whose rest does not come is stuck one timeout after it arrived, and the message says how long
        ch.append(head);
        drain(ch, sink);
        uc_log::printer::Clock::sleep_for(RttChannel::frameTimeout - 20ms);
        drain(ch, sink);
        CHECK(ch.buffer.size() == 3 && sink.errors.empty(), "not before the timeout");
        // while the transport says more of the ring is on its way, it is not stuck yet
        uc_log::printer::Clock::sleep_for(5 * RttChannel::frameTimeout);
        drain(ch, sink, false, true);
        CHECK(ch.buffer.size() == 3 && sink.errors.empty(), "nor while more is to come");
        drain(ch, sink, false);
        CHECK(ch.buffer.empty() && sink.errors.size() == 1
                && sink.errors[0].contains("resync: dropped 3 bytes of 1 stuck frame")
                && sink.errors[0].contains("nothing of the frame for")
                && !sink.errors[0].contains("more of its ring"),
              "then it is, and said with its age (and nothing about more to come: none was)");
    }

    // "More of this ring is on its way" holds the timeout back for moreTimeout, not for good: a transport brings a
    // cut record's rest with the ring's next blocks, and a frame that is still not whole then never will be (bytes
    // that look like a frame's start, or a rest that cannot come because the reader itself holds the probe's
    // stream by not acknowledging what lies behind the unfinished record). What lies behind it is decoded.
    {
        RttChannel ch;
        Sink       sink;
        ch.append(stuckStart(200));
        drain(ch, sink, false, true);
        uc_log::printer::Clock::sleep_for(RttChannel::moreTimeout - 20ms);
        auto const frame = makeFrame(1);
        ch.append(frame);   // the ring's next block: the frame at the front is not finished by it
        drain(ch, sink, false, true);
        CHECK(sink.messages.empty() && sink.errors.empty() && ch.buffer.size() == 4 + frame.size(),
              "held back while more is to come, for moreTimeout from its first bytes");
        uc_log::printer::Clock::sleep_for(40ms);
        drain(ch, sink, false, true);
        CHECK(sink.messages.size() == 1 && sink.messages[0] == "world" && ch.buffer.empty(),
              "then it is stuck all the same, and the frame behind it is decoded");
        CHECK(sink.errors.size() == 1
                && sink.errors[0].contains("resync: dropped 4 bytes of 1 stuck frame")
                && sink.errors[0].contains("although more of its ring was to come"),
              "said, with what it waited for");
        // a halt holds it for as long as it lasts
        ch.append(stuckStart(200));
        drain(ch, sink, true, true);
        uc_log::printer::Clock::sleep_for(3 * RttChannel::moreTimeout);
        drain(ch, sink, true, true);
        CHECK(ch.buffer.size() == 4 && sink.errors.size() == 1,
              "a halted target's frame is not timed out");
    }

    // A line lost to its format and a damaged stream, told apart by the kind (remote_fmt::ParseError) - never by the
    // words: a time value fmt cannot take ("time value out of range", no "bad format" prefix) and a spec fmt refuses
    // are both format errors, each frame consumed whole; garbage before them is a stream error.
    {
        std::unordered_map<std::uint16_t, std::string> const catalog{
          {3,
           "t {:%H}\x1e"
           "d1/1f8"      },
          {4,
           "v {:Z}\x1e"
           "u4"          },
          {0, "hello\x1e"},
        };
        std::vector<std::byte> stream{std::byte{0x01},
                                      std::byte{0x02}};   // no frame start: skipped
        auto const             huge = std::bit_cast<std::array<std::byte, 8>>(1e300);
        stream.insert(stream.end(), {start, std::byte{3}, std::byte{0}});
        stream.insert(stream.end(), huge.begin(), huge.end());
        stream.push_back(end);
        stream.insert(stream.end(), {start, std::byte{4}, std::byte{0}, std::byte{5}, end});
        auto const hello = makeFrame(0);
        stream.insert(stream.end(), hello.begin(), hello.end());

        RttChannel                                                  ch;
        std::vector<std::string>                                    messages;
        std::vector<std::pair<remote_fmt::ParseError, std::string>> errors;
        ch.append(stream);
        ch.drain(
          [&](std::size_t, std::string_view msg, auto) { messages.emplace_back(msg); },
          0,
          catalog,
          [&](std::string_view m, remote_fmt::ParseError kind) { errors.emplace_back(kind, m); },
          false,
          false,
          false);
        CHECK(messages == std::vector<std::string>{"hello"} && ch.buffer.empty(),
              "both refused frames consumed, the next one decoded");
        std::size_t formats{};
        std::size_t streams{};
        for(auto const& [kind, text] : errors) {
            if(kind == remote_fmt::ParseError::format) {
                ++formats;
            } else {
                ++streams;
                CHECK(text.contains("corrupted data removed 2 bytes"), "the garbage, said once");
            }
        }
        CHECK(formats == 2 && streams == 1, "two format errors, one stream error");
        if(formats != 2 || streams != 1) {
            for(auto const& [kind, text] : errors) {
                std::printf("  %s: %s\n",
                            kind == remote_fmt::ParseError::format ? "format" : "stream",
                            text.c_str());
            }
        }
        CHECK(!errors.empty() && errors.front().first == remote_fmt::ParseError::format
                && errors.front().second.starts_with("time value out of range"),
              "the time value is a format error too, whatever its words");
    }

    // behindHole(): the frame cut by it goes, the bytes behind it are searched for the first whole frame - also past a
    // start that asks for bytes to come -, and from there everything is as ever
    {
        RttChannel ch;
        Sink       sink;
        ch.append(std::vector<std::byte>{start, std::byte{0}});
        drain(ch, sink);
        ch.behindHole();
        ch.append(std::vector<std::byte>(3, std::byte{0x11}));
        ch.append(stuckStart(120));
        CHECK(!drain(ch, sink) && ch.buffer.size() == 4,
              "no whole frame yet: kept from its first start on");
        CHECK(sink.errors.empty(), "nothing said yet");
        ch.append(makeFrame(1));
        CHECK(drain(ch, sink) && sink.messages == std::vector<std::string>{"world"}
                && ch.buffer.empty(),
              "the first whole one, at once");
        CHECK(sink.errors.size() == 1 && sink.errors[0].contains("dropped 9 bytes"),
              "said with the bytes on both sides of the hole");
        ch.append(stuckStart(120));
        ch.append(makeFrame(0));
        CHECK(!drain(ch, sink) && ch.buffer.size() == 8,
              "behind it a frame that waits for its bytes waits");
    }
    {
        RttChannel ch;
        Sink       sink;
        ch.behindHole();
        ch.append(makeFrame(0));
        CHECK(drain(ch, sink) && sink.messages.size() == 1 && sink.errors.empty(),
              "a hole between two frames: nothing dropped, nothing said");
    }

    // resume(): another channel goes on where this one stopped - with the bytes it holds, and behind a hole with that
    {
        RttChannel first;
        Sink       sink;
        first.append(std::vector<std::byte>{start, std::byte{0}});
        drain(first, sink);
        CHECK(!first.unfinished().nothing() && !first.unfinished().behindHole,
              "a frame's head: its bytes, and no hole");
        first.behindHole();
        first.append(std::vector<std::byte>(3, std::byte{0x11}));
        drain(first, sink);
        CHECK(first.buffer.empty()
                && first.unfinished().behindHole == std::optional<std::size_t>{5},
              "behind a hole, with no byte to keep: still something for the next one");
        RttChannel second;
        second.resume(first.unfinished());
        second.append(std::vector<std::byte>(2, std::byte{0x11}));
        second.append(makeFrame(1));
        CHECK(drain(second, sink) && sink.messages == std::vector<std::string>{"world"},
              "the first whole frame");
        CHECK(sink.errors.size() == 1
                && sink.errors[0].contains("dropped 7 bytes of lines cut by a hole"),
              "what both dropped said once, and as the hole's");
        CHECK(second.unfinished().nothing(), "and nothing left over");
    }

    // the last read of a session: what its end cut is not stuck, however old, and stays in the buffer; a whole frame
    // behind a head that is stuck comes out all the same
    {
        RttChannel ch;
        Sink       sink;
        ch.append(stuckStart(120));
        drain(ch, sink);
        uc_log::printer::Clock::sleep_for(2 * RttChannel::frameTimeout);
        CHECK(!drain(ch, sink, false, false, true) && ch.buffer.size() == 4 && sink.errors.empty(),
              "cut by the session's end: kept, nothing said");
        ch.append(makeFrame(1));
        CHECK(drain(ch, sink, false, false, true)
                && sink.messages == std::vector<std::string>{"world"} && sink.errors.size() == 1,
              "a whole frame behind a stuck head: it comes out, the head said");
    }

    // A ring that was full as the channel began, of a target that cuts its records there (cutsAtFullRing): what is cut in
    // the reach of its end is told as that, once; damage anywhere else stays an error.
    {
        struct Cut {
            RttChannel               ch{};
            Sink                     sink{};
            std::vector<std::size_t> told{};
        };

        // 100 whole records, then a head without its tail, a tail without its head and a last whole one: `ring` bytes
        auto const backlog = [] {
            std::vector<std::byte> bytes;
            auto const             add = [&](std::vector<std::byte> const& b) {
                bytes.insert(bytes.end(), b.begin(), b.end());
            };
            for(int i = 0; i != 100; ++i) { add(makeFrame(0)); }
            add({std::byte{'t'}, std::byte{'a'}, end});
            add(makeFrame(1));
            add({start, std::byte{2}, std::byte{0}, std::byte{40}, std::byte{'x'}});
            return bytes;
        }();
        // the ring holds one byte less than its size; `free` bytes of it were left
        auto const sizeFor = [&](std::uint32_t free) {
            return static_cast<std::uint32_t>(backlog.size()) + 1U + free;
        };
        for(bool const expected : {true, false}) {
            Cut c;
            c.ch.onCut = [&c](std::size_t bytes) { c.told.push_back(bytes); };
            if(expected) { c.ch.cutsAtFullRing(sizeFor(3)); }
            c.ch.append(backlog);
            drain(c.ch, c.sink);
            // the log goes on behind the full ring's end with a tail whose head found no room
            c.ch.append(std::array{std::byte{'y'}, std::byte{'z'}, end});
            for(int i = 0; i != 20; ++i) { c.ch.append(makeFrame(1)); }
            uc_log::printer::Clock::sleep_for(2 * RttChannel::frameTimeout);
            drain(c.ch, c.sink);
            CHECK(c.sink.messages.size() == 121 && c.ch.buffer.empty(),
                  "full ring: every whole record on both sides of the seam");
            CHECK(expected ? c.sink.errors.empty() : !c.sink.errors.empty(),
                  "full ring: the seam is an error only where no cut is expected");
            CHECK(expected ? c.told == std::vector<std::size_t>{11} : c.told.empty(),
                  "full ring: and told once with its bytes where it is");
        }
        {
            // damage in the middle of the backlog, and damage behind the seam
            Cut c;
            c.ch.onCut = [&c](std::size_t bytes) { c.told.push_back(bytes); };
            c.ch.cutsAtFullRing(sizeFor(3));
            auto damaged = backlog;
            damaged[40]  = std::byte{'q'};
            c.ch.append(damaged);
            drain(c.ch, c.sink);
            CHECK(c.sink.errors.size() == 1 && c.sink.errors[0].contains("corrupted data"),
                  "full ring: a damaged byte far in front of its end is an error");
            for(int i = 0; i != 20; ++i) { c.ch.append(makeFrame(1)); }
            uc_log::printer::Clock::sleep_for(2 * RttChannel::frameTimeout);
            drain(c.ch, c.sink);
            CHECK(c.told.size() == 1 && c.sink.errors.size() == 1, "full ring: then the seam");
            c.ch.append(std::array{std::byte{'q'}, std::byte{'q'}});
            c.ch.append(makeFrame(1));
            drain(c.ch, c.sink);
            CHECK(c.sink.errors.size() == 2 && c.told.size() == 1,
                  "full ring: damage behind the seam is an error");
        }
        {
            // a hole in the stream: where the full ring ended is not known any more
            Cut c;
            c.ch.onCut = [&c](std::size_t bytes) { c.told.push_back(bytes); };
            c.ch.cutsAtFullRing(sizeFor(3));
            c.ch.append(makeFrame(0));
            c.ch.behindHole();
            c.ch.append(backlog);
            uc_log::printer::Clock::sleep_for(2 * RttChannel::frameTimeout);
            drain(c.ch, c.sink);
            CHECK(!c.sink.errors.empty() && c.told.empty(), "full ring: behind a hole all is said");
        }
        {
            // a hole while a cut is not told yet (the head behind it waits for its rest): the cut's bytes are told then
            Cut c;
            c.ch.onCut = [&c](std::size_t bytes) { c.told.push_back(bytes); };
            c.ch.cutsAtFullRing(sizeFor(3));
            c.ch.append(backlog);
            drain(c.ch, c.sink);
            CHECK(c.sink.errors.empty() && c.told.empty(),
                  "full ring: a cut is not told while more of it can come");
            c.ch.behindHole();
            CHECK(c.told == std::vector<std::size_t>{3}, "full ring: a hole ends the cut");
            c.ch.append(makeFrame(1));
            drain(c.ch, c.sink);
            CHECK(c.sink.messages.size() == 102 && c.sink.errors.size() == 1 && c.told.size() == 1,
                  "full ring: and what the hole cut is said as damage");
        }
    }

    // What a full ring cuts is one run around its end: its bounds, and when it is told.
    {
        struct Cut {
            RttChannel               ch{};
            Sink                     sink{};
            std::vector<std::size_t> told{};

            // `records` whole records in a ring of `size` bytes, full as the channel begins
            Cut(int           records,
                std::uint32_t size) {
                ch.onCut = [this](std::size_t bytes) { told.push_back(bytes); };
                ch.cutsAtFullRing(size);
                for(int i = 0; i != records; ++i) { ch.append(makeFrame(0)); }
            }

            Cut(Cut const&)            = delete;
            Cut& operator=(Cut const&) = delete;
        };

        static constexpr std::array lostHead{std::byte{'t'}, std::byte{'a'}, end};
        static constexpr std::array lostTail{start,
                                             std::byte{2},
                                             std::byte{0},
                                             std::byte{40},
                                             std::byte{'x'}};
        {
            // 100 records of 4 bytes, a head; the full ring ends 3 bytes behind it
            Cut c{100, 409};
            c.ch.append(lostTail);
            c.ch.append(std::vector<std::byte>(65536, std::byte{'q'}));
            c.ch.append(makeFrame(1));
            drain(c.ch, c.sink);
            CHECK(
              c.told == std::vector<std::size_t>{8 + RttChannel::cutReach}
                && c.sink.errors.size() == 1
                && c.sink.errors[0].contains("corrupted data removed 65277 bytes")
                && c.sink.messages.size() == 101,
              "full ring: a stream broken on behind it is damage, but for the reach of the cut");
        }
        {
            // heads that never get their rest, each stuck for its own timeout
            Cut c{100, 409};
            drain(c.ch, c.sink);
            for(int i = 0; i != 200; ++i) {
                c.ch.append(lostTail);
                uc_log::printer::Clock::sleep_for(2 * RttChannel::frameTimeout);
                drain(c.ch, c.sink);
            }
            CHECK(c.told == std::vector<std::size_t>{8 + RttChannel::cutReach},
                  "full ring: broken heads one behind the other are told as its cut once");
            CHECKF(c.sink.errors.size() == 200 - ((8 + RttChannel::cutReach) / lostTail.size())
                     && c.sink.errors.back().contains("dropped 5 bytes of 1 stuck frame"),
                   "full ring: and are damage from its reach on (%zu errors, the last: %s)",
                   c.sink.errors.size(),
                   c.sink.errors.empty() ? "" : c.sink.errors.back().c_str());
        }
        {
            // a tail that comes in three passes, the last one behind the full ring's end
            Cut c{100, 403};
            for(auto const& part :
                {
                  std::vector{std::byte{'t'}, std::byte{'a'}},
                  std::vector{std::byte{'i'}, std::byte{'l'}},
                  std::vector{std::byte{'e'},            end}
            })
            {
                c.ch.append(part);
                drain(c.ch, c.sink);
            }
            c.ch.append(makeFrame(1));
            drain(c.ch, c.sink);
            CHECK(c.told == std::vector<std::size_t>{6} && c.sink.errors.empty()
                    && c.sink.messages.size() == 101,
                  "full ring: a tail read in pieces is one cut");
        }
        {
            // several records cut in its reach, each read in a pass of its own
            Cut c{100, 501};
            for(int i = 0; i != 3; ++i) {
                c.ch.append(lostHead);
                c.ch.append(makeFrame(1));
                drain(c.ch, c.sink);
            }
            CHECK(c.told.empty() && c.sink.errors.empty(),
                  "full ring: nothing is told in front of its end");
            drain(c.ch, c.sink, false, false, true);
            CHECK(c.told == std::vector<std::size_t>{9} && c.sink.messages.size() == 103,
                  "full ring: the session's end tells the cut");
        }
        {
            // a target that logs no more: told once nothing comes any more, unless it is halted in the record
            Cut c{100, 404};
            c.ch.append(lostHead);
            drain(c.ch, c.sink);
            uc_log::printer::Clock::sleep_for(RttChannel::moreTimeout + 100ms);
            drain(c.ch, c.sink, true);
            CHECK(c.told.empty(),
                  "full ring: a halted target may still write the cut record's rest");
            drain(c.ch, c.sink, false, true);
            CHECK(c.told.empty(), "full ring: or more of the ring is on its way");
            drain(c.ch, c.sink);
            drain(c.ch, c.sink);
            CHECK(c.told == std::vector<std::size_t>{3} && c.sink.errors.empty(),
                  "full ring: a target that logs no more: told all the same");
            c.ch.append(lostHead);
            c.ch.append(makeFrame(1));
            drain(c.ch, c.sink);
            CHECK(c.told.size() == 1 && c.sink.errors.size() == 1,
                  "full ring: what is broken long behind it is damage");
        }
        {
            // a ring whose reading pauses for long in front of its end: the seam is still to come
            Cut c{80, 411};
            drain(c.ch, c.sink);
            uc_log::printer::Clock::sleep_for(RttChannel::moreTimeout + 100ms);
            drain(c.ch, c.sink);
            for(int i = 0; i != 20; ++i) { c.ch.append(makeFrame(0)); }
            c.ch.append(lostHead);
            for(int i = 0; i != 5; ++i) { c.ch.append(makeFrame(1)); }
            drain(c.ch, c.sink);
            CHECK(c.told == std::vector<std::size_t>{3} && c.sink.errors.empty(),
                  "full ring: a pause in front of its end does not end the seam");
        }
        {
            // a whole record in the reach whose text the host cannot render: its line is lost to its format, said as such
            Cut c{100, 420};
            c.ch.append(
              std::array{start, std::byte{3}, std::byte{0}, std::byte{1}, std::byte{'x'}, end});
            c.ch.append(makeFrame(1));
            drain(c.ch, c.sink);
            CHECK(c.sink.errors.size() == 1 && c.told.empty(),
                  "full ring: a format error there is said");
        }
    }

    return uc_log::test::report();
}
