// uc_log/host_rtt/Rings.hpp against a simulated target (support/FakeRtt.hpp: a control block in a byte array, the
// firmware's side of its rings): every byte once and in order across sessions that end in the middle of the stream,
// down rings, a block that is not there, the cap of a pass, a boot at every place of a pass, an epoch that is odd at
// open - and what the reader this was taken from could not be made to do in a test: a memory access that fails at
// each place of a pass.
#include "support/Check.hpp"
#include "support/FakeRtt.hpp"
#include "uc_log/host_rtt/Rings.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
namespace Block = uc_log::host_rtt::Block;
using uc_log::host_rtt::Cap;
using uc_log::host_rtt::PassEnd;
using Rings = uc_log::host_rtt::Rings<4>;

// target RAM from 0x20000000: the block at its start, two up rings (97 bytes: not a power of two, wraps at odd places;
// and 2048) and one down ring of 31
struct Target {
    static constexpr std::uint32_t base      = 0x2000'0000;
    static constexpr std::uint32_t firstBuf  = base + 0x100;
    static constexpr std::uint32_t firstSize = 97;
    static constexpr std::uint32_t downBuf   = base + 0x200;
    static constexpr std::uint32_t downSize  = 31;
    static constexpr std::uint32_t epoch     = base + 0x380;
    static constexpr std::uint32_t bigBuf    = base + 0x400;
    static constexpr std::uint32_t bigSize   = 2048;
    static constexpr std::uint32_t firstRead
      = base + Block::descriptorAt(0) + Block::readOffsetField;
    static constexpr std::uint32_t bigRead = base + Block::descriptorAt(1) + Block::readOffsetField;

    static constexpr std::array<uc_log::test::RingSpec, 2> up{
      uc_log::test::RingSpec{.buffer = firstBuf, .size = firstSize},
      uc_log::test::RingSpec{  .buffer = bigBuf,   .size = bigSize}
    };
    static constexpr std::array<uc_log::test::RingSpec, 1> down{
      uc_log::test::RingSpec{.buffer = downBuf, .size = downSize}
    };

    std::array<std::byte, 0x400 + bigSize> ram{};
    uc_log::test::FakeMemory               memory{ram, base};
    uc_log::test::FakeRttBlock             rtt{memory, base, up, down};

    // `count` bytes into up ring `ring`, numbered on from `from`; false: no room
    bool produce(std::size_t  ring,
                 std::uint8_t from,
                 std::size_t  count) {
        std::vector<std::byte> bytes;
        for(std::size_t i = 0; i != count; ++i) {
            bytes.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(from + i)));
        }
        return rtt.produce(ring, bytes);
    }

    void boot() { rtt.reinit(epoch); }
};

// The reader's surroundings: the target's memory, a time that only waits move, and a hook before every access - it
// sees the access's number (0 is the first after reset()) and says whether the access works; a case puts a boot or a
// failure exactly where it wants it.
struct Env {
    explicit Env(Target& target UC_LOG_LIFETIMEBOUND) : memory_{target.memory} {}

    explicit Env(uc_log::test::FakeMemory& memory UC_LOG_LIFETIMEBOUND) : memory_{memory} {}

    std::function<bool(unsigned)> before{};
    unsigned                      accesses{};
    std::chrono::microseconds     time{};
    std::chrono::microseconds     waited{};
    std::chrono::microseconds     accessTime{};   // what every access takes
    /// The next access fails, uncounted (BatchEnv: the access that failed in a list fails again when asked for alone).
    bool failNextUncounted{};

    void reset() { accesses = 0; }

    bool read(std::uint32_t        address,
              std::span<std::byte> out) {
        if(!allowed()) { return false; }
        for(std::size_t i = 0; i != out.size(); ++i) {
            out[i] = memory_.getByte(address + static_cast<std::uint32_t>(i));
        }
        return true;
    }

    bool write(std::uint32_t              address,
               std::span<std::byte const> data) {
        if(!allowed()) { return false; }
        memory_.putBytes(address, data);
        return true;
    }

    bool writeWord(std::uint32_t address,
                   std::uint32_t value) {
        if(!allowed()) { return false; }
        memory_.put32(address, value);
        return true;
    }

    std::chrono::microseconds now() {
        time += 1us;   // an access takes time
        return time;
    }

    void wait(std::chrono::microseconds d) {
        time += d;
        waited += d;
    }

private:
    bool allowed() {
        if(std::exchange(failNextUncounted, false)) { return false; }
        auto const index = accesses++;
        time += accessTime;
        return !before || before(index);
    }

    uc_log::test::FakeMemory& memory_;
};

static_assert(uc_log::host_rtt::Environment<Env>);

struct Bench {
    Target                       target{};
    Env                          env{target};
    std::array<std::byte, 4096>  first{};
    std::array<std::byte, 4096>  big{};
    std::array<std::uint32_t, 2> taken{};

    std::optional<Rings> open(bool withEpoch = true) {
        return Rings::open(env,
                           Target::base,
                           3,
                           withEpoch ? std::optional<std::uint32_t>{Target::epoch} : std::nullopt);
    }

    uc_log::host_rtt::Pass pass(Rings& rings,
                                Cap    cap = Cap::halfWhenShared) {
        std::array<std::span<std::byte>, 2> const outs{std::span<std::byte>{first},
                                                       std::span<std::byte>{big}};
        env.reset();
        return rings.readAll(env, outs, taken, cap);
    }
};

void stream() {
    Bench        b;
    std::uint8_t produced{};
    std::uint8_t expected{};
    unsigned     wrong{};
    unsigned     got{};
    unsigned     sessions{};
    // the firmware writes records of 1..13 bytes; a session reads one or two passes and ends, whatever is left
    for(unsigned round = 0; round != 400; ++round) {
        std::size_t const record = 1 + (round % 13);
        if(b.target.produce(0, produced, record)) {
            produced = static_cast<std::uint8_t>(produced + record);
        }
        auto rings = b.open(false);
        CHECK(rings.has_value(), "the block opens");
        if(!rings) { return; }
        ++sessions;
        for(unsigned p = 0; p != 1 + (round % 2); ++p) {
            auto const pass = b.pass(*rings);
            CHECK(pass.end == PassEnd::done, "a pass on a quiet link is done");
            for(std::uint32_t i = 0; i != b.taken[0]; ++i) {
                if(std::to_integer<std::uint8_t>(b.first[i]) != expected) { ++wrong; }
                ++expected;
                ++got;
            }
        }
    }
    CHECK(wrong == 0, "every byte in order, none twice, none missing");
    CHECK(expected == produced, "all of them");
    CHECK(sessions == 400 && got > 2000, "across sessions that ended in the middle of the stream");
}

void downRing() {
    Bench b;
    auto  rings = b.open(false);
    CHECK(rings.has_value() && rings->up().size() == 2 && rings->down().size() == 1
            && rings->down()[0].size == Target::downSize && rings->up()[1].buffer == Target::bigBuf,
          "two up rings and a down ring, as the block describes them");
    if(!rings) { return; }
    std::vector<std::byte> sent;
    std::vector<std::byte> received;
    std::uint8_t           next{};
    for(unsigned round = 0; round != 50; ++round) {
        std::array<std::byte, 20> data{};
        for(auto& d : data) { d = static_cast<std::byte>(next++); }
        auto const n = rings->write(b.env, 0, data);
        CHECK(n.has_value() && *n <= Target::downSize - 1, "at most the free room");
        if(!n) { return; }
        auto const taken = std::span{data}.first(*n);
        sent.insert(sent.end(), taken.begin(), taken.end());
        next
          = static_cast<std::uint8_t>(next - (data.size() - *n));   // what did not fit comes again
        if(round % 3 == 2) {
            auto const out = b.target.rtt.consume(0);
            received.insert(received.end(), out.begin(), out.end());
        }
    }
    auto const out = b.target.rtt.consume(0);
    received.insert(received.end(), out.begin(), out.end());
    CHECK(sent == received && sent.size() > 100, "down bytes arrive in order");
    CHECK(rings->write(b.env, 1, std::array<std::byte, 1>{}) == std::size_t{0},
          "a down ring nobody has takes nothing");
    b.env.before = [](unsigned) { return false; };
    CHECK(!rings->write(b.env, 0, std::array<std::byte, 1>{}).has_value(),
          "a memory failure is said");
}

void notABlock() {
    {
        Bench b;
        CHECK(!Rings::open(b.env, 0, 3).has_value(), "no address: no session");
        CHECK(!Rings::open(b.env, Target::base, 0).has_value(), "no buffers: no session");
        CHECK(!Rings::open(b.env, Target::base, 2).has_value(),
              "another number of buffers than the block has");
        CHECK(!Rings::open(b.env, Target::base, 9).has_value(),
              "more buffers than the reader holds");
        b.target.memory.put32(Target::firstRead, Target::firstSize);
        CHECK(!b.open(false).has_value(), "a read offset outside its ring");
        b.target.memory.put32(Target::firstRead, 0);
        b.env.before = [](unsigned) { return false; };
        CHECK(!b.open(false).has_value(), "a block that cannot be read");
    }
    {
        Bench b;
        auto  rings = b.open(false);
        CHECK(rings.has_value(), "opens");
        if(!rings) { return; }
        CHECK(b.target.produce(0, 0, 10), "ten bytes");
        b.target.rtt.clearId();
        auto const pass = b.pass(*rings);
        CHECK(pass.end == PassEnd::done && b.taken[0] == 0 && !rings->state().there,
              "the id gone: a pass reads nothing and says the block is not there");
        CHECK(!b.open(false).has_value(), "and it does not open");
        b.target.rtt.writeId();
        CHECK(b.pass(*rings).end == PassEnd::done && b.taken[0] == 10 && rings->state().there
                && rings->state().upRings == 2 && rings->state().downRings == 1,
              "the id back: the bytes are still there");
    }
    {
        Bench b;
        auto  rings = b.open(false);
        if(!rings) { return; }
        b.target.memory.put32(Target::bigRead, Target::bigSize + 5);
        auto const pass = b.pass(*rings);
        CHECK(pass.end == PassEnd::offsetsOutOfRange && pass.ring == 1,
              "offsets out of range end the session instead of reading outside the ring");
    }
}

void cap() {
    Bench b;
    auto  rings = b.open(false);
    if(!rings) { return; }
    // 1800 bytes in the big ring, 60 in the small one: with both holding data a pass takes at most half of each, and
    // never less than 512 where there is that much
    for(unsigned i = 0; i != 18; ++i) {
        CHECK(b.target.produce(1, 0, 100), "room in the big ring");
    }
    CHECK(b.target.produce(0, 0, 60), "room in the small ring");
    CHECK(b.pass(*rings).end == PassEnd::done && b.taken[0] == 60 && b.taken[1] == 1024,
          "shared: the small ring whole (under 512), half of the big one");
    CHECK(b.pass(*rings).end == PassEnd::done && b.taken[0] == 0 && b.taken[1] == 776,
          "alone: the rest of it in one pass");
    for(unsigned i = 0; i != 18; ++i) { CHECK(b.target.produce(1, 0, 100), "room again"); }
    CHECK(b.target.produce(0, 0, 60), "and in the small ring");
    CHECK(b.pass(*rings, Cap::none).end == PassEnd::done && b.taken[0] == 60 && b.taken[1] == 1800,
          "the drain: every ring whole");
    CHECK(rings->transferred() == 60U + 1024U + 776U + 60U + 1800U,
          "the bytes handed out, counted");
    // a ring that alone holds data is not held to half
    for(unsigned i = 0; i != 18; ++i) { CHECK(b.target.produce(1, 0, 100), "room once more"); }
    CHECK(b.pass(*rings).end == PassEnd::done && b.taken[0] == 0 && b.taken[1] == 1800,
          "alone with more than half: whole");
    // an out the caller does not give is a ring that is not read, and none the pass is shared with
    CHECK(b.target.produce(0, 0, 5), "five bytes in the small ring");
    for(unsigned i = 0; i != 18; ++i) { CHECK(b.target.produce(1, 0, 100), "the big one filled"); }
    std::array<std::span<std::byte>, 2> const onlyBig{std::span<std::byte>{},
                                                      std::span<std::byte>{b.big}};
    b.env.reset();
    CHECK(rings->readAll(b.env, onlyBig, b.taken).end == PassEnd::done && b.taken[0] == 0
            && b.taken[1] == 1800,
          "an empty out: its ring keeps its bytes, the other is read whole");
    CHECK(b.pass(*rings).end == PassEnd::done && b.taken[0] == 5,
          "for the pass that asks for them");
}

// A pass over one ring with data, fenced by the epoch, is these accesses: 0 the header and descriptors, 1 the ring's
// bytes (2 too when they wrap), then the epoch, the read offset, the epoch again. A boot is put before each of the
// last three.
void bootInsideAPass() {
    struct Case {
        unsigned    beforeAccess;
        bool        lands;
        char const* what;
    };

    for(Case const c :
        {
          Case{2, false,       "before the epoch read in front of the write: the write is skipped"},
          Case{3,  true, "between that read and the write: the stale offset lands and is put back"},
          Case{4, false,       "after the write: it went into the old block, which the boot reset"}
    })
    {
        Bench b;
        auto  rings = b.open();
        CHECK(rings.has_value() && rings->epochKnown(), "a fenced session");
        if(!rings) { return; }
        CHECK(b.target.produce(0, 0, 40), "the old boot's 40 bytes");
        b.env.before = [&](unsigned access) {
            if(access == c.beforeAccess) {
                b.target.boot();
                // the new boot logs at once
                CHECK(b.target.produce(0, 100, 7), "the new boot's 7 bytes");
            }
            return true;
        };
        auto const pass = b.pass(*rings);
        b.env.before    = {};
        CHECKF(pass.end == PassEnd::reinit && rings->reinitSeen(), "%s: the boot is seen", c.what);
        CHECKF(b.taken[0] == 0, "%s: nothing of the pass is handed out", c.what);
        CHECKF(rings->landed().has_value() == c.lands, "%s: landed or not", c.what);
        CHECKF(b.target.memory.get32(Target::firstRead) == 0,
               "%s: the read offset is the new block's 0",
               c.what);
        if(auto const landed = rings->landed()) {
            CHECK(landed->ring == 0 && landed->staleOffset == 40 && landed->writeOffset == 7
                    && landed->size == Target::firstSize
                    && landed->bytesForALoss() == Target::firstSize && landed->window > 0us,
                  "what landed: the old boot's end, the new boot's write offset, the window");
        }
        // the next session reads the new boot from its first byte
        auto next = b.open();
        CHECK(next.has_value() && next->sessionEpoch() != rings->sessionEpoch(),
              "a new session, another epoch");
        if(!next) { return; }
        CHECK(b.pass(*next).end == PassEnd::done && b.taken[0] == 7 && b.first[0] == std::byte{100}
                && b.first[6] == std::byte{106},
              "every new byte exactly once");
    }
}

void bootBetweenPasses() {
    Bench b;
    auto  rings = b.open();
    if(!rings) { return; }
    CHECK(b.target.produce(0, 0, 20), "twenty bytes");
    CHECK(b.pass(*rings).end == PassEnd::done && b.taken[0] == 20 && !rings->reinitSeen(), "read");
    b.target.boot();
    CHECK(b.pass(*rings).end == PassEnd::done && b.taken[0] == 0 && !rings->reinitSeen(),
          "a new boot that has written nothing: the pass reads nothing, ends nothing");
    CHECK(b.target.produce(0, 50, 9), "the new boot logs");
    CHECK(b.pass(*rings).end == PassEnd::reinit && b.taken[0] == 0 && rings->reinitSeen(),
          "its bytes do not come out of the old session");
    CHECK(b.target.memory.get32(Target::firstRead) == 0, "and its read offset stays 0");
}

void oddEpoch() {
    {
        // a boot is re-initialising the block: open() waits for the epoch to turn even
        Bench b;
        b.target.memory.put32(Target::epoch, 7);
        unsigned polls{};
        b.env.before = [&](unsigned) {
            // the fourth look at anything finds the boot done
            if(++polls == 4) { b.target.memory.put32(Target::epoch, 8); }
            return true;
        };
        auto const rings = b.open();
        CHECK(rings.has_value() && rings->epochKnown() && rings->sessionEpoch() == 8
                && !rings->staleSkipped().has_value(),
              "an odd epoch that settles: the session begins with the even one");
        CHECK(b.env.waited >= 1ms && b.env.waited < 200ms, "after a short wait");
    }
    {
        // odd for good: a boot that died in its init
        Bench b;
        CHECK(b.target.produce(0, 0, 33) && b.target.produce(1, 0, 100),
              "bytes of a boot that is over");
        b.target.memory.put32(Target::epoch, 7);
        auto const rings = b.open();
        CHECK(rings.has_value() && rings->sessionEpoch() == 7, "it opens on the odd epoch");
        CHECK(b.env.waited >= 200ms && b.env.waited < 202ms,
              "after the settle time, and no longer");
        CHECK(rings && rings->staleSkipped() == 133U, "every unread byte skipped unread, counted");
        CHECK(b.target.memory.get32(Target::firstRead) == 33
                && b.target.memory.get32(Target::bigRead) == 100,
              "the read offsets are at the write offsets");
    }
    {
        // an epoch that cannot be read: the session runs without the fence
        Bench b;
        b.env.before = [](unsigned access) { return access != 1; };   // 0: the block, 1: the epoch
        auto const rings = b.open();
        CHECK(rings.has_value() && !rings->epochKnown(), "no fence, but a session");
    }
}

void failures() {
    // the block cannot be read
    {
        Bench b;
        auto  rings = b.open();
        if(!rings) { return; }
        CHECK(b.target.produce(0, 0, 10), "ten bytes");
        b.env.before    = [](unsigned access) { return access != 0; };
        auto const pass = b.pass(*rings);
        CHECK(pass.end == PassEnd::failed && pass.unsaved == 0 && b.taken[0] == 0,
              "nothing read, nothing lost");
        b.env.before = {};
        CHECK(b.pass(*rings).end == PassEnd::done && b.taken[0] == 10,
              "the next pass has the bytes");
    }
    // the first ring's bytes, its epoch or its offset write fail: nothing was moved in the target
    for(unsigned failing : {1U, 2U, 3U}) {
        Bench b;
        auto  rings = b.open();
        if(!rings) { return; }
        CHECK(b.target.produce(0, 0, 10), "ten bytes");
        b.env.before    = [&](unsigned access) { return access != failing; };
        auto const pass = b.pass(*rings);
        CHECKF(pass.end == PassEnd::failed && pass.unsaved == 0 && b.taken[0] == 0
                 && b.target.memory.get32(Target::firstRead) == 0,
               "access %u fails: the pass fails, the read offset has not moved",
               failing);
        b.env.before = {};
        CHECK(b.pass(*rings).end == PassEnd::done && b.taken[0] == 10 && b.first[9] == std::byte{9},
              "and the next pass reads the same bytes");
    }
    // the epoch check behind the first ring's offset write fails: the bytes are gone from the target, and said so
    {
        Bench b;
        auto  rings = b.open();
        if(!rings) { return; }
        CHECK(b.target.produce(0, 0, 10), "ten bytes");
        b.env.before    = [](unsigned access) { return access != 4; };
        auto const pass = b.pass(*rings);
        CHECK(pass.end == PassEnd::failed && pass.unsaved == 10 && b.taken[0] == 0
                && !rings->reinitSeen(),
              "failed behind the write: ten bytes not handed out, counted as unsaved");
        CHECK(b.target.memory.get32(Target::firstRead) == 10, "(their read offset was written)");
    }
    // the second ring fails after the first was read: the first ring's bytes are the caller's
    for(unsigned failing : {5U, 6U, 7U}) {
        Bench b;
        auto  rings = b.open();
        if(!rings) { return; }
        CHECK(b.target.produce(0, 0, 10) && b.target.produce(1, 20, 30), "bytes in both rings");
        b.env.before    = [&](unsigned access) { return access != failing; };
        auto const pass = b.pass(*rings);
        CHECKF(pass.end == PassEnd::failedAfterData && b.taken[0] == 10 && b.taken[1] == 0
                 && b.first[0] == std::byte{0} && b.first[9] == std::byte{9},
               "access %u fails: the first ring's ten bytes are handed out, then the failure",
               failing);
        CHECKF(b.target.memory.get32(Target::bigRead) == 0,
               "access %u: the second ring keeps its bytes",
               failing);
        b.env.before = {};
        CHECK(b.pass(*rings).end == PassEnd::done && b.taken[0] == 0 && b.taken[1] == 30
                && b.big[0] == std::byte{20},
              "which the next pass reads");
    }
}

// ---- readInto(): the pass that takes what the rings hold, its accesses as lists

using uc_log::host_rtt::Access;
using uc_log::host_rtt::Part;
using uc_log::host_rtt::PassBounds;

// The same surroundings with batch(): a list is carried out by the same accesses (so an access has the same number
// in both), as far as `most` says - what a probe's burst does that met a busy target in its middle.
struct BatchEnv : Env {
    explicit BatchEnv(Target& target) : Env{target} {}

    explicit BatchEnv(uc_log::test::FakeMemory& memory) : Env{memory} {}

    std::function<std::size_t(unsigned, std::size_t)>
             most{};   // (the list's number, its length) -> accesses of it batch() makes
    unsigned lists{};
    unsigned longest{};

    std::size_t batch(std::span<Access const> list) {
        auto const  limit = most ? std::min(most(lists, list.size()), list.size()) : list.size();
        std::size_t done{};
        ++lists;
        longest = std::max(longest, static_cast<unsigned>(list.size()));
        for(; done != limit; ++done) {
            auto const& a = list[done];
            if(!(a.isRead() ? read(a.address, a.out) : writeWord(a.address, a.value))) {
                failNextUncounted = true;
                break;
            }
        }
        return done;
    }
};

static_assert(uc_log::host_rtt::BatchEnvironment<BatchEnv>);
static_assert(!uc_log::host_rtt::BatchEnvironment<Env>);

template<typename E>
struct IntoBench {
    Target                      target{};
    E                           env{target};
    std::array<std::byte, 4096> buffer{};
    std::array<Part, 2>         parts{};

    std::optional<Rings> open(bool withEpoch = true) {
        return Rings::open(env,
                           Target::base,
                           3,
                           withEpoch ? std::optional<std::uint32_t>{Target::epoch} : std::nullopt);
    }

    uc_log::host_rtt::Pass pass(Rings&            rings,
                                Cap               cap    = Cap::halfWhenShared,
                                PassBounds const& bounds = {},
                                std::size_t       room   = 4096) {
        env.reset();
        return rings.readInto(env, std::span{buffer}.first(room), parts, cap, bounds);
    }

    [[nodiscard]] std::span<std::byte const> of(std::size_t ring) const {
        return std::span<std::byte const>{buffer}.subspan(parts[ring].at, parts[ring].bytes);
    }
};

void allotments() {
    using uc_log::host_rtt::Ring;
    std::array<Ring, 4> const rings{
      Ring{.descriptor = 0, .buffer = 0,  .size = 1024, .namePointer = 0, .flags = 0},
      Ring{.descriptor = 0, .buffer = 0,  .size = 4096, .namePointer = 0, .flags = 0},
      Ring{.descriptor = 0, .buffer = 0, .size = 16384, .namePointer = 0, .flags = 0},
      Ring{.descriptor = 0, .buffer = 0,  .size = 4096, .namePointer = 0, .flags = 0}
    };

    struct Case {
        std::array<std::uint32_t, 4> avails;
        Cap                          cap;
        std::size_t                  budget;
        std::size_t                  first;
        std::array<std::uint32_t, 4> takes;
        char const*                  what;
    };

    for(Case const& c :
        {
          Case{          {0, 4095, 0, 0},
               Cap::halfWhenShared,
               4096, 0,
               {0, 4095, 0, 0},
               "one ring alone is taken whole"                                        },
          Case{          {0, 4095, 0, 0},
               Cap::halfWhenShared,
               1000, 0,
               {0, 1000, 0, 0},
               "one ring alone, as far as the budget goes"                            },
          Case{        {100, 300, 0, 50},
               Cap::halfWhenShared,
               4096, 0,
               {100, 300, 0, 50},
               "several that fit: each what it holds"                                 },
          Case{{1023, 4095, 16383, 4095},
               Cap::halfWhenShared,
               4096, 0,
               {1024 - 512, 1024 + 512, 1024, 1024},
               "all full: a share each, the small ring's half, its rest to the ring that asks "
               "first after it"                                                       },
          Case{{1023, 4095, 16383, 4095},
               Cap::halfWhenShared,
               4096, 2,
               {512, 1024, 1024 + 512, 1024},
               "the same with ring 2 asking first"                                    },
          Case{         {10, 4095, 0, 0},
               Cap::halfWhenShared,
               4096, 0,
               {10, 2048, 0, 0},
               "two rings: the big one's half (the cap), although the budget has room"},
          Case{         {10, 4095, 0, 0},
               Cap::none,
               4096, 0,
               {10, 4086, 0, 0},
               "no cap: the big one up to the budget"                                 },
          Case{     {600, 600, 600, 600},
               Cap::halfWhenShared,
               1000, 3,
               {250, 250, 250, 250},
               "an equal share where none has more than its share to give"            },
          Case{             {0, 0, 0, 0},
               Cap::halfWhenShared,
               4096, 0,
               {0, 0, 0, 0},
               "nothing held: nothing taken"                                          },
          Case{         {10, 4095, 0, 0},
               Cap::halfWhenShared,
               0, 0,
               {0, 0, 0, 0},
               "no budget: nothing taken"                                             }
    })
    {
        std::array<std::uint32_t, 4> takes{};
        Rings::allot(c.avails, rings, c.cap, c.budget, c.first, takes);
        CHECKF(takes == c.takes,
               "%s (got %u %u %u %u)",
               c.what,
               takes[0],
               takes[1],
               takes[2],
               takes[3]);
        std::uint64_t sum{};
        for(std::size_t i = 0; i != 4; ++i) {
            sum += takes[i];
            CHECKF(takes[i] <= c.avails[i], "%s: never more than a ring holds", c.what);
        }
        CHECKF(sum <= c.budget, "%s: never more than the budget", c.what);
    }
}

// every byte of both rings once and in order, whatever the room of a pass, with and without batch()
template<typename E>
void intoStreamOf(char const* which) {
    for(std::size_t room : {std::size_t{4096}, std::size_t{700}, std::size_t{64}, std::size_t{7}}) {
        IntoBench<E>                b;
        std::array<std::uint8_t, 2> produced{};
        std::array<std::uint8_t, 2> expected{};
        unsigned                    wrong{};
        std::array<unsigned, 2>     got{};
        auto                        rings = b.open();
        CHECK(rings.has_value(), "the block opens");
        if(!rings) { return; }
        for(unsigned round = 0; round != 600; ++round) {
            for(std::size_t ring = 0; ring != 2; ++ring) {
                std::size_t const record = ring == 0 ? 1 + (round % 13) : 1 + ((round * 7) % 301);
                if(b.target.produce(ring, produced[ring], record)) {
                    produced[ring] = static_cast<std::uint8_t>(produced[ring] + record);
                }
            }
            if(round % 3 == 1) { continue; }   // the rings fill up between two passes, and wrap
            auto const pass
              = b.pass(*rings, round % 5 == 0 ? Cap::none : Cap::halfWhenShared, {}, room);
            CHECK(pass.end == PassEnd::done, "a pass on a quiet link is done");
            CHECK(b.parts[0].bytes + b.parts[1].bytes <= room, "never more than the room");
            for(std::size_t ring = 0; ring != 2; ++ring) {
                for(auto const byte : b.of(ring)) {
                    if(std::to_integer<std::uint8_t>(byte) != expected[ring]) { ++wrong; }
                    ++expected[ring];
                    ++got[ring];
                }
            }
        }
        // what is left: passes until both rings are read to their write offsets
        for(unsigned p = 0; p != 4096 && !(p != 0 && rings->caughtUp()); ++p) {
            CHECK(b.pass(*rings, Cap::none, {}, room).end == PassEnd::done, "done");
            for(std::size_t ring = 0; ring != 2; ++ring) {
                for(auto const byte : b.of(ring)) {
                    if(std::to_integer<std::uint8_t>(byte) != expected[ring]) { ++wrong; }
                    ++expected[ring];
                    ++got[ring];
                }
            }
        }
        CHECKF(wrong == 0,
               "%s, room %zu: every byte in order, none twice, none missing",
               which,
               room);
        CHECKF(expected == produced && rings->caughtUp(), "%s, room %zu: all of them", which, room);
        CHECKF(room >= 700 ? got[0] > 1000 && got[1] > 20000 : got[0] + got[1] > 2000,
               "%s, room %zu: across many wraps",
               which,
               room);
        CHECKF(rings->transferred() == got[0] + got[1], "%s, room %zu: counted", which, room);
    }
}

void intoStream() {
    intoStreamOf<Env>("one access at a time");
    intoStreamOf<BatchEnv>("as lists");
}

// the whole of a ring in one pass, round its end; what a pass leaves is told (left())
void intoTakesTheRing() {
    IntoBench<BatchEnv> b;
    auto                rings = b.open();
    if(!rings) { return; }
    // the read offset into the middle: 1500 bytes read, then the ring filled to its last free byte
    CHECK(b.target.produce(1, 0, 1500) && b.pass(*rings).end == PassEnd::done
            && b.parts[1].bytes == 1500,
          "1500 bytes read");
    CHECK(b.target.produce(1, 0, 2047), "the ring full: 2047 bytes round its end");
    b.env.lists     = 0;
    auto const pass = b.pass(*rings);
    CHECK(pass.end == PassEnd::done && !pass.byTime && b.parts[1] == (Part{.at = 0, .bytes = 2047}),
          "one pass takes them all");
    unsigned wrong{};
    for(std::size_t i = 0; i != 2047; ++i) {
        if(b.of(1)[i] != static_cast<std::byte>(static_cast<std::uint8_t>(i))) { ++wrong; }
    }
    CHECK(wrong == 0, "in the ring's order across the wrap");
    CHECK(b.env.lists == 3 && b.env.accesses == 7,
          "as three lists: the block; both stretches and the epoch; the offset, the epoch and the "
          "next look");
    CHECK(rings->caughtUp() && rings->left()[1] == 0, "caught up");
    CHECK(b.target.memory.get32(Target::bigRead) == (1500 + 2047) % Target::bigSize,
          "the read offset behind them");
    // a pass with less room leaves bytes, and says how many
    CHECK(b.target.produce(1, 0, 900) && b.target.produce(0, 0, 50), "bytes in both rings");
    CHECK(b.pass(*rings, Cap::halfWhenShared, {}, 600).end == PassEnd::done
            && b.parts[0].bytes == 50 && b.parts[1].bytes == 550 && b.parts[1].at == 50,
          "room for 600: the small ring's 50, 550 of the big one's behind them");
    CHECK(!rings->caughtUp() && rings->left()[0] == 0 && rings->left()[1] == 350,
          "350 left in the big ring");
    // no room: no read, nothing moved
    b.env.accesses = 0;
    CHECK(b.pass(*rings, Cap::halfWhenShared, PassBounds{.most = 0, .readTime = {}}).end
              == PassEnd::done
            && b.parts[1].bytes == 0 && rings->left()[1] == 350,
          "no room: nothing taken");
    CHECK(b.env.accesses == 1, "(the block was looked at, nothing else)");
    CHECK(b.pass(*rings, Cap::halfWhenShared, PassBounds{.most = 100, .readTime = {}}).end
              == PassEnd::done
            && b.parts[1].bytes == 100 && rings->left()[1] == 250,
          "room for 100 by the bounds: 100 taken");
}

// the time bound: the first group is read whatever it costs, then the pass ends with what it has
void intoByTime() {
    IntoBench<BatchEnv> b;
    auto                rings = b.open();
    if(!rings) { return; }
    CHECK(b.target.produce(1, 0, 2047), "the ring full");
    // an access takes 3 ms: the first 1024 bytes are over the 4 ms bound together with the block's read
    b.env.accessTime = 3ms;
    auto pass = b.pass(*rings, Cap::halfWhenShared, PassBounds{.most = 4096, .readTime = 4ms});
    CHECK(pass.end == PassEnd::done && pass.byTime && b.parts[1].bytes == 1024,
          "ended by time behind its first group, which is the caller's");
    CHECK(b.env.accesses == 5,
          "the block, the group, the epoch, the offset and the epoch: no look behind them");
    CHECK(b.target.memory.get32(Target::bigRead) == 1024 && rings->left()[1] == 1023
            && !rings->caughtUp(),
          "committed: the read offset behind the group, the rest left and told");
    CHECK(b.of(1)[0] == std::byte{0} && b.of(1)[1023] == std::byte{0xFF}, "its bytes");
    // fast accesses: the rest in one more step
    b.env.accessTime = 1us;
    b.env.lists      = 0;
    pass = b.pass(*rings, Cap::halfWhenShared, PassBounds{.most = 4096, .readTime = 4ms});
    CHECK(pass.end == PassEnd::done && !pass.byTime && b.parts[1].bytes == 1023
            && rings->caughtUp(),
          "within the time: all of the rest");
    CHECK(b.of(1)[0] == std::byte{0} && b.of(1)[1022] == std::byte{0xFE}, "in order");
    // time left behind the first group: a second step, of a group at least (so the pass is over its bound by one
    // group's time at most)
    CHECK(b.target.produce(1, 0, 2047), "the ring full again");
    b.env.accessTime
      = 1000us;   // the block 1 ms, the first group (round the ring's end: two accesses) 2 ms
    b.env.lists = 0;
    pass        = b.pass(*rings, Cap::halfWhenShared, PassBounds{.most = 4096, .readTime = 4ms});
    CHECK(pass.end == PassEnd::done && !pass.byTime && b.parts[1].bytes == 2047
            && rings->caughtUp(),
          "3 ms gone behind the first group, 4 ms allowed: the second step takes the rest");
    CHECK(b.env.lists == 4, "the block, two steps of reading, the offsets");
    // no bound: one step
    CHECK(b.target.produce(1, 0, 2047), "and again");
    b.env.lists = 0;
    pass        = b.pass(*rings);
    CHECK(pass.end == PassEnd::done && !pass.byTime && b.parts[1].bytes == 2047 && b.env.lists == 3,
          "without a time bound the bytes are one step");
}

// A pass its time bound ends has read from its first ring only, where that gives a group: which ring is the first
// moves on a ring a pass. (Always the block's first ring, a ring behind one that is written all the time was never
// read: on a probe whose passes end by time a record of it that a block had cut waited for its rest for good - and
// the client, which acknowledges nothing behind an unfinished record, with it, until the probe's stream was full.)
void intoInTurn() {
    static constexpr std::uint32_t                         base  = 0x2000'0000;
    static constexpr std::uint32_t                         epoch = base + 0x380;
    static constexpr std::array<uc_log::test::RingSpec, 4> up{
      uc_log::test::RingSpec{ .buffer = base + 0x400, .size = 4096},
      uc_log::test::RingSpec{.buffer = base + 0x1400, .size = 4096},
      uc_log::test::RingSpec{.buffer = base + 0x2400,  .size = 256},
      uc_log::test::RingSpec{.buffer = base + 0x2500,  .size = 256}
    };
    std::array<std::byte, 0x2600> ram{};
    uc_log::test::FakeMemory      memory{ram, base};
    uc_log::test::FakeRttBlock    rtt{memory, base, up};
    BatchEnv                      env{memory};
    rtt.reinit(epoch);
    auto rings = Rings::open(env, base, 4, std::optional<std::uint32_t>{epoch});
    CHECK(rings.has_value(), "opened");
    if(!rings) { return; }
    std::array<std::byte, 4096> buffer{};
    std::array<Part, 4>         parts{};
    // a ring's bytes are its number: what a part holds is seen to be its ring's
    auto const bytes = [](std::size_t ring, std::size_t n) {
        return std::vector<std::byte>(n, static_cast<std::byte>(0xA0U + ring));
    };
    auto const busy = [&](std::size_t ring) {
        while(rtt.filled(rtt.upDescriptor(ring)) < 3000) {
            if(!rtt.produce(ring, bytes(ring, 500))) { break; }
        }
    };
    std::array<std::uint32_t, 4> taken{};
    bool                         own  = true;
    auto const                   pass = [&] {
        env.reset();
        auto const end = rings->readInto(env,
                                         buffer,
                                         parts,
                                         Cap::halfWhenShared,
                                         PassBounds{.most = 4096, .readTime = 4ms});
        for(std::size_t i = 0; i != 4; ++i) {
            taken[i] += parts[i].bytes;
            for(std::byte const b :
                std::span<std::byte const>{buffer}.subspan(parts[i].at, parts[i].bytes))
            {
                own = own && b == static_cast<std::byte>(0xA0U + i);
            }
        }
        return end;
    };
    // the first ring is written all the time, the last holds 40 bytes, the others nothing
    CHECK(rtt.produce(3, bytes(3, 40)), "40 bytes in the last ring");
    env.accessTime = 3ms;   // a pass ends by time behind its first group
    unsigned passesUntilTheLast{};
    for(unsigned n = 1; n != 9; ++n) {
        busy(0);
        CHECKF(pass().end == PassEnd::done, "pass %u", n);
        if(passesUntilTheLast == 0 && parts[3].bytes != 0) { passesUntilTheLast = n; }
    }
    CHECK(taken[3] == 40 && passesUntilTheLast != 0 && passesUntilTheLast <= 2,
          "the ring behind the busy one is read by the second pass at the latest");
    CHECK(taken[0] >= 7 * 1024 - 40,
          "and the busy ring by every pass, with what the first group leaves it");
    CHECK(memory.get32(rtt.upDescriptor(3) + Block::readOffsetField) == 40,
          "its read offset written");
    // every ring with bytes is the first within as many passes as rings give bytes
    CHECK(rtt.produce(2, bytes(2, 30)) && rtt.produce(3, bytes(3, 30)),
          "30 bytes in the two small rings");
    taken = {};
    for(unsigned n = 0; n != 2; ++n) {
        busy(0);
        static_cast<void>(pass());
    }
    CHECK(taken[2] == 30 && taken[3] == 30 && taken[0] != 0,
          "both small rings read within two passes");
    // two busy rings side by side have every other pass each (the rings without bytes are no one's turn)
    taken = {};
    for(unsigned n = 0; n != 8; ++n) {
        busy(0);
        busy(1);
        static_cast<void>(pass());
    }
    CHECK(taken[0] == 4 * 1024 && taken[1] == 4 * 1024, "two busy rings: a pass each in turn");
    CHECK(own, "every part held its own ring's bytes");
}

// Rings::chase(): a pass goes on for a ring that alone gives bytes and fills fast for its size - each round reads
// what the ring got, writes its read offset, checks the epoch behind it and looks at the rings again in that list.
template<typename E>
void intoChaseOf(char const* which) {
    static constexpr std::uint32_t bigWrite
      = Target::base + Block::descriptorAt(1) + Block::writeOffsetField;
    static constexpr std::uint32_t least   = Rings::chaseLeast(Target::bigSize);   // 256
    auto const                     inOrder = [](std::span<std::byte const> bytes, unsigned from) {
        for(std::size_t i = 0; i != bytes.size(); ++i) {
            if(bytes[i] != static_cast<std::byte>(static_cast<std::uint8_t>(from + i))) {
                return false;
            }
        }
        return true;
    };
    // The accesses: 0 the block; 1 the bytes, 2 the epoch; 3 the offset, 4 the epoch, 5 the look; then a round:
    // 6 the bytes, 7 the epoch; 8 the offset, 9 the epoch, 10 the look; the next round from 11 on.
    {
        IntoBench<E> b;
        auto         rings = b.open();
        if(!rings) { return; }
        CHECK(b.target.produce(1, 0, 300), "300 bytes");
        b.env.before = [&](unsigned access) {
            if(access == 1) {
                CHECK(b.target.produce(1, 300 % 256, 400), "400 more while they are read");
            }
            if(access == 6) {
                CHECK(b.target.produce(1, 700 % 256, 260), "260 more while those are");
            }
            if(access == 11) {
                CHECK(b.target.produce(1, 960 % 256, 100), "100 more: less than the least");
            }
            return true;
        };
        auto const pass = b.pass(*rings);
        b.env.before    = {};
        CHECKF(pass.end == PassEnd::done && !pass.byTime
                 && b.parts[1] == (Part{.at = 0, .bytes = 960}),
               "%s: the pass went on for what was written while it read: %u bytes",
               which,
               b.parts[1].bytes);
        CHECKF(inOrder(b.of(1), 0), "%s: every byte once, in the ring's order", which);
        CHECKF(b.target.memory.get32(Target::bigRead) == 960 && rings->left()[1] == 100
                 && !rings->caughtUp(),
               "%s: the read offset behind them; the 100 are left, and said to be",
               which);
        CHECKF(b.env.accesses == 16,
               "%s: the pass and two rounds (%u accesses)",
               which,
               b.env.accesses);
        CHECKF(b.pass(*rings).end == PassEnd::done && b.parts[1].bytes == 100
                 && inOrder(b.of(1), 960 % 256),
               "%s: the next pass takes them",
               which);
    }
    // the read offset is written round by round: a round that fails leaves the rounds before with the caller
    for(unsigned failing : {6U, 7U, 8U, 9U}) {
        IntoBench<E> b;
        auto         rings = b.open();
        if(!rings) { return; }
        CHECK(b.target.produce(1, 0, 300), "300 bytes");
        b.env.before = [&](unsigned access) {
            if(access == 1) { CHECK(b.target.produce(1, 300 % 256, 400), "400 more"); }
            return access != failing;
        };
        auto const pass = b.pass(*rings);
        b.env.before    = {};
        // the offset written (8) and the epoch behind it unread (9): the round's bytes are gone from the target
        bool const gone = failing == 9;
        CHECKF(pass.end == PassEnd::failed && pass.unsaved == (gone ? 400U : 0U)
                 && b.parts[1].bytes == 300 && inOrder(b.of(1), 0)
                 && b.target.memory.get32(Target::bigRead) == (gone ? 700U : 300U),
               "%s, access %u fails: the first 300 are handed out, the round's 400 %s",
               which,
               failing,
               gone ? "said to be unsaved" : "stay in the ring");
    }
    // a round round the ring's end: both stretches, in order
    {
        IntoBench<E> b;
        auto         rings = b.open();
        if(!rings) { return; }
        CHECK(b.target.produce(1, 0, 1700) && b.pass(*rings).end == PassEnd::done
                && b.parts[1].bytes == 1700,
              "the offsets near the ring's end");
        CHECK(b.target.produce(1, 0, 300), "300 bytes up to offset 2000");
        b.env.before = [&](unsigned access) {
            if(access == 1) {
                CHECK(b.target.produce(1, 300 % 256, 400), "400 more, round the end at 2048");
            }
            return true;
        };
        auto const pass = b.pass(*rings);
        b.env.before    = {};
        CHECKF(pass.end == PassEnd::done && b.parts[1].bytes == 700 && inOrder(b.of(1), 0)
                 && b.target.memory.get32(Target::bigRead) == (1700 + 700) % Target::bigSize,
               "%s: a round across the ring's end: its two stretches in order",
               which);
    }
    // a read offset that is not the one the pass wrote: the block is not as the pass left it - no round
    {
        IntoBench<E> b;
        auto         rings = b.open();
        if(!rings) { return; }
        CHECK(b.target.produce(1, 0, 300), "300 bytes");
        b.env.before = [&](unsigned access) {
            if(access == 5) {
                CHECK(b.target.produce(1, 300 % 256, 400), "400 more");
                b.target.memory.put32(Target::bigRead, 100);
            }
            return true;
        };
        auto const pass = b.pass(*rings);
        b.env.before    = {};
        CHECKF(pass.end == PassEnd::done && b.parts[1].bytes == 300
                 && b.target.memory.get32(Target::bigRead) == 100 && b.env.accesses == 6,
               "%s: somebody else's read offset in the look: the pass ends, nothing read from it "
               "or written",
               which);
    }
    // a round takes a group at most; what it leaves is told when the pass ends there (its look failing)
    {
        IntoBench<E> b;
        auto         rings = b.open();
        if(!rings) { return; }
        CHECK(b.target.produce(1, 0, 300), "300 bytes");
        b.env.before = [&](unsigned access) {
            if(access == 1) { CHECK(b.target.produce(1, 300 % 256, 1500), "1500 more"); }
            return access != 10;
        };
        auto const pass = b.pass(*rings);
        b.env.before    = {};
        CHECKF(pass.end == PassEnd::done && b.parts[1].bytes == 300 + Rings::firstGroup
                 && rings->left()[1] == 1500 - Rings::firstGroup && !rings->caughtUp(),
               "%s: a round of one group; the 476 it left are told",
               which);
    }
    // a pass that fills its room does not look
    {
        IntoBench<E> b;
        auto         rings = b.open();
        if(!rings) { return; }
        CHECK(b.target.produce(1, 0, 500), "500 bytes");
        auto const pass
          = b.pass(*rings, Cap::halfWhenShared, PassBounds{.most = 300, .readTime = {}});
        CHECKF(pass.end == PassEnd::done && !pass.byTime && b.parts[1].bytes == 300
                 && b.env.accesses == 5,
               "%s: room for 300 of 500: no look behind the offset (%u accesses)",
               which,
               b.env.accesses);
    }
    // a look that fails is a look not taken
    {
        IntoBench<E> b;
        auto         rings = b.open();
        if(!rings) { return; }
        CHECK(b.target.produce(1, 0, 300), "300 bytes");
        b.env.before    = [&](unsigned access) { return access != 5; };
        auto const pass = b.pass(*rings);
        b.env.before    = {};
        CHECKF(pass.end == PassEnd::done && b.parts[1].bytes == 300
                 && b.target.memory.get32(Target::bigRead) == 300,
               "%s: the look fails: the pass is done as one without",
               which);
    }
    // a boot in a round: before its epoch (D2) nothing of the round is written; behind it the offset that landed in
    // the new block is found and put back - the rounds before stay the caller's either way
    for(unsigned bootAt : {6U, 7U, 8U, 9U}) {
        IntoBench<E> b;
        auto         rings = b.open();
        if(!rings) { return; }
        CHECK(b.target.produce(1, 0, 300), "300 bytes");
        b.env.before = [&](unsigned access) {
            if(access == 1) { CHECK(b.target.produce(1, 300 % 256, 400), "400 more"); }
            if(access == bootAt) {
                b.target.boot();
                CHECK(b.target.produce(1, 200, 9), "the new boot logs");
            }
            return true;
        };
        auto const pass = b.pass(*rings);
        b.env.before    = {};
        CHECKF(pass.end == PassEnd::reinit && rings->reinitSeen() && b.parts[1].bytes == 300
                 && inOrder(b.of(1), 0),
               "%s, a boot before access %u: seen, the old boot's first 300 handed out",
               which,
               bootAt);
        CHECKF(rings->landedAll().size() == (bootAt == 8 ? 1U : 0U)
                 && b.target.memory.get32(Target::bigRead) == 0,
               "%s, access %u: the new block's read offset is its 0",
               which,
               bootAt);
    }
    // what ends it: less than the least, another ring with bytes, the room, the time, an offset out of range
    {
        IntoBench<E> b;
        auto         rings = b.open();
        if(!rings) { return; }
        CHECK(b.target.produce(1, 0, least - 1), "less than the least at the start");
        CHECKF(b.pass(*rings).end == PassEnd::done && b.env.accesses == 5,
               "%s: a ring that gives little is not looked at again (%u accesses)",
               which,
               b.env.accesses);
        CHECK(b.target.produce(1, 0, 300), "300 bytes");
        b.env.before = [&](unsigned access) {
            if(access == 1) {
                CHECK(b.target.produce(1, 0, 400) && b.target.produce(0, 0, 5), "more in both");
            }
            return true;
        };
        auto pass    = b.pass(*rings);
        b.env.before = {};
        CHECKF(pass.end == PassEnd::done && b.parts[1].bytes == 300 && b.parts[0].bytes == 0
                 && rings->left()[0] == 5 && rings->left()[1] == 400 && b.env.accesses == 6,
               "%s: another ring has bytes: the pass ends, both are left for the next",
               which);
        CHECK(b.pass(*rings).end == PassEnd::done && b.parts[0].bytes == 5
                && b.parts[1].bytes == 400,
              "which takes both");
        // the room
        CHECK(b.target.produce(1, 0, 300), "300 bytes");
        b.env.before = [&](unsigned access) {
            if(access == 1 || access == 6) { CHECK(b.target.produce(1, 0, 400), "400 more"); }
            return true;
        };
        pass         = b.pass(*rings, Cap::halfWhenShared, PassBounds{.most = 900, .readTime = {}});
        b.env.before = {};
        CHECKF(pass.end == PassEnd::done && pass.byTime && b.parts[1].bytes == 700
                 && rings->left()[1] == 400,
               "%s: room for 900: the round that fits, not the 200 of a round that would not be "
               "one - and said",
               which);
        CHECK(b.pass(*rings).end == PassEnd::done && b.parts[1].bytes == 400, "the rest");
        // the time
        CHECK(b.target.produce(1, 0, 300), "300 bytes");
        b.env.accessTime = 1ms;
        b.env.before     = [&](unsigned access) {
            if(access == 1) { CHECK(b.target.produce(1, 0, 400), "400 more"); }
            return true;
        };
        pass = b.pass(*rings, Cap::halfWhenShared, PassBounds{.most = 4096, .readTime = 4ms});
        b.env.before     = {};
        b.env.accessTime = {};
        CHECKF(pass.end == PassEnd::done && pass.byTime && b.parts[1].bytes == 300
                 && rings->left()[1] == 400,
               "%s: the time over behind the pass's own accesses: ended by time, 400 left",
               which);
        CHECK(b.pass(*rings).end == PassEnd::done && b.parts[1].bytes == 400, "the rest");
        // an offset out of range in the look: as D1
        CHECK(b.target.produce(1, 0, 300), "300 bytes");
        b.env.before = [&](unsigned access) {
            if(access == 5) { b.target.memory.put32(bigWrite, Target::bigSize); }
            return true;
        };
        pass         = b.pass(*rings);
        b.env.before = {};
        CHECKF(
          pass.end == PassEnd::offsetsOutOfRange && pass.ring == 1 && b.parts[1].bytes == 300,
          "%s: a write offset out of range in the look: said, the 300 read before are the caller's",
          which);
    }
    // two rings give bytes: no look behind the pass, whichever of them it read last (the pass goes on for a ring
    // that ALONE gives bytes)
    {
        IntoBench<E> b;
        auto         rings = b.open();
        if(!rings) { return; }
        for(unsigned n = 0; n != 2; ++n) {
            CHECK(b.target.produce(0, 0, 30) && b.target.produce(1, 0, 600), "bytes in both");
            b.env.before = [&](unsigned access) {
                if(access == 1) {
                    CHECK(b.target.produce(0, 0, 10) && b.target.produce(1, 0, 400),
                          "more in both meanwhile");
                }
                return true;
            };
            auto const pass = b.pass(*rings);
            b.env.before    = {};
            CHECKF(pass.end == PassEnd::done && b.parts[0].bytes == 30 && b.parts[1].bytes == 600
                     && rings->left()[0] == 0 && rings->left()[1] == 0,
                   "%s: two rings gave bytes: the rings are not looked at again (round %u)",
                   which,
                   n);
            CHECK(b.pass(*rings).end == PassEnd::done && b.parts[0].bytes == 10
                    && b.parts[1].bytes == 400,
                  "the next pass takes what came meanwhile");
        }
    }
}

void intoChase() {
    intoChaseOf<Env>("one access at a time");
    intoChaseOf<BatchEnv>("as lists");
}

// a boot before every access of a pass over two rings, one access at a time and as lists: seen, nothing handed out,
// every read offset the new block's 0, each stale offset that landed told - and the new boot read from its first byte
template<typename E>
void intoBootOf(char const* which) {
    // the accesses of the pass: 0 the block; 1, 2 the rings' bytes; 3 the epoch (D2); 4, 5 the offsets; 6 the epoch (D3)
    for(unsigned at = 0; at != 7; ++at) {
        IntoBench<E> b;
        auto         rings = b.open();
        CHECK(rings.has_value() && rings->epochKnown(), "a fenced session");
        if(!rings) { return; }
        CHECK(b.target.produce(0, 0, 40) && b.target.produce(1, 50, 300), "the old boot's bytes");
        b.env.before = [&](unsigned access) {
            if(access == at) {
                b.target.boot();
                CHECK(b.target.produce(0, 100, 7) && b.target.produce(1, 200, 9),
                      "the new boot logs at once");
            }
            return true;
        };
        auto const pass = b.pass(*rings);
        b.env.before    = {};
        if(at == 0) {
            // before the block is read: the pass reads the new boot's offsets, and D2 sees the epoch
            CHECKF(pass.end == PassEnd::reinit && rings->landedAll().empty(),
                   "%s: boot first",
                   which);
        } else {
            CHECKF(pass.end == PassEnd::reinit && rings->reinitSeen(),
                   "%s, a boot before access %u: seen",
                   which,
                   at);
        }
        CHECKF(b.parts[0].bytes == 0 && b.parts[1].bytes == 0,
               "%s, access %u: nothing of the pass is handed out",
               which,
               at);
        // between D2's read and a write: that write and every later one land
        std::size_t const lands = at == 4 ? 2 : at == 5 ? 1 : 0;
        CHECKF(rings->landedAll().size() == lands && rings->landed().has_value() == (lands != 0),
               "%s, access %u: %zu read offsets landed in the new block",
               which,
               at,
               lands);
        if(lands == 2) {
            auto const first = rings->landedAll()[0];
            CHECK(first.ring == 0 && first.staleOffset == 40 && first.writeOffset == 7
                    && first.size == Target::firstSize && first.window > 0us,
                  "the first: the old boot's end, the new boot's write offset, the window");
        }
        if(lands != 0) {
            auto const last = rings->landedAll().back();
            CHECK(last.ring == 1 && last.staleOffset == 300 && last.writeOffset == 9
                    && last.size == Target::bigSize,
                  "the big ring's");
        }
        CHECKF(b.target.memory.get32(Target::firstRead) == 0
                 && b.target.memory.get32(Target::bigRead) == 0,
               "%s, access %u: both read offsets are the new block's 0",
               which,
               at);
        auto next = b.open();
        CHECK(next.has_value() && next->sessionEpoch() != rings->sessionEpoch(), "a new session");
        if(!next) { return; }
        CHECKF(b.pass(*next).end == PassEnd::done && b.parts[0].bytes == 7 && b.parts[1].bytes == 9
                 && b.of(0)[0] == std::byte{100} && b.of(0)[6] == std::byte{106}
                 && b.of(1)[0] == std::byte{200} && b.of(1)[8] == std::byte{208},
               "%s, access %u: every new byte exactly once",
               which,
               at);
    }
}

void intoBoot() {
    intoBootOf<Env>("one access at a time");
    intoBootOf<BatchEnv>("as lists");
}

// an access that fails, at every place of a pass over two rings
template<typename E>
void intoFailuresOf(char const* which) {
    for(unsigned failing = 0; failing != 7; ++failing) {
        IntoBench<E> b;
        auto         rings = b.open();
        if(!rings) { return; }
        CHECK(b.target.produce(0, 0, 10) && b.target.produce(1, 20, 30), "bytes in both rings");
        b.env.before         = [&](unsigned access) { return access != failing; };
        auto const pass      = b.pass(*rings);
        b.env.before         = {};
        auto const firstRead = b.target.memory.get32(Target::firstRead);
        auto const bigRead   = b.target.memory.get32(Target::bigRead);
        if(failing <= 4) {
            // the block, the bytes, the epoch in front of the writes, the first write: nothing moved
            CHECKF(pass.end == PassEnd::failed && pass.unsaved == 0 && b.parts[0].bytes == 0
                     && b.parts[1].bytes == 0 && firstRead == 0 && bigRead == 0,
                   "%s, access %u fails: the pass fails, no read offset has moved",
                   which,
                   failing);
            CHECKF(b.pass(*rings).end == PassEnd::done && b.parts[0].bytes == 10
                     && b.parts[1].bytes == 30 && b.of(0)[9] == std::byte{9}
                     && b.of(1)[0] == std::byte{20},
                   "%s, access %u: the next pass reads the same bytes",
                   which,
                   failing);
        } else if(failing == 5) {
            // the second ring's offset: the first ring's bytes are the caller's (the look for a boot is access 6)
            CHECKF(pass.end == PassEnd::failedAfterData && b.parts[0].bytes == 10
                     && b.parts[1].bytes == 0 && b.of(0)[0] == std::byte{0}
                     && b.of(0)[9] == std::byte{9} && firstRead == 10 && bigRead == 0,
                   "%s: the second offset write fails: the first ring's ten bytes are handed out",
                   which);
            CHECKF(rings->left()[0] == 0 && rings->left()[1] == 30, "%s: what is left", which);
            CHECKF(b.pass(*rings).end == PassEnd::done && b.parts[0].bytes == 0
                     && b.parts[1].bytes == 30 && b.of(1)[0] == std::byte{20},
                   "%s: the second ring's bytes come with the next pass",
                   which);
        } else {
            // the epoch behind the writes: the bytes are gone from the target, and said so
            CHECKF(pass.end == PassEnd::failed && pass.unsaved == 40 && b.parts[0].bytes == 0
                     && b.parts[1].bytes == 0 && !rings->reinitSeen() && firstRead == 10
                     && bigRead == 30,
                   "%s: failed behind the writes: forty bytes not handed out, counted as unsaved",
                   which);
        }
    }
    // a boot, and the look for it behind a failed write: the rings written are put back, nothing is handed out
    {
        IntoBench<E> b;
        auto         rings = b.open();
        if(!rings) { return; }
        CHECK(b.target.produce(0, 0, 10) && b.target.produce(1, 20, 30), "bytes in both rings");
        b.env.before = [&](unsigned access) {
            if(access == 4) { b.target.boot(); }   // between D2 and the first write: it lands
            return access != 5;
        };
        auto const pass = b.pass(*rings);
        b.env.before    = {};
        CHECKF(pass.end == PassEnd::reinit && b.parts[0].bytes == 0
                 && rings->landedAll().size() == 1 && rings->landedAll()[0].ring == 0
                 && b.target.memory.get32(Target::firstRead) == 0,
               "%s: a write that landed in front of a write that failed is found and put back",
               which);
    }
}

void intoFailures() {
    intoFailuresOf<Env>("one access at a time");
    intoFailuresOf<BatchEnv>("as lists");
}

// A list that ends early at every place (the target was busy for one transfer): what batch() left is made one
// access at a time, and the pass is the same pass - with a boot before every access and with every access failing.
void batchedEqualsClassic() {
    struct Outcome {
        PassEnd                      end{};
        std::uint32_t                unsaved{};
        std::array<Part, 2>          parts{};
        std::vector<std::byte>       bytes{};
        std::array<std::uint32_t, 2> readOffsets{};
        std::array<std::uint32_t, 2> left{};
        std::size_t                  landed{};
        unsigned                     accesses{};
        bool                         operator==(Outcome const&) const = default;
    };

    // Both rings wrap in the pass under test: its accesses are the block (0), four stretches of bytes (1-4), the
    // epoch (5), two offsets (6, 7), the epoch (8), and after a boot up to two looks (9, 10) and two repairs (11, 12).
    auto const run = [](auto& b, int bootAt, int failAt, auto const& underTest) {
        Outcome o{};
        auto    rings = b.open();
        if(!rings) { return o; }
        CHECK(b.target.produce(0, 3, 90) && b.target.produce(1, 50, 1900), "bytes in both rings");
        CHECK(b.pass(*rings, Cap::none).end == PassEnd::done && rings->caughtUp(), "a first pass");
        CHECK(b.target.produce(0, 3, 60) && b.target.produce(1, 50, 1000), "more, round both ends");
        underTest();
        b.env.before = [&b, bootAt, failAt](unsigned access) {
            if(static_cast<int>(access) == bootAt) {
                b.target.boot();
                CHECK(b.target.produce(0, 100, 7), "the new boot logs");
            }
            return static_cast<int>(access) != failAt;
        };
        auto const pass = b.pass(*rings);
        b.env.before    = {};
        o.end           = pass.end;
        o.unsaved       = pass.unsaved;
        o.parts         = b.parts;
        for(std::size_t ring = 0; ring != 2; ++ring) {
            o.bytes.insert(o.bytes.end(), b.of(ring).begin(), b.of(ring).end());
        }
        o.readOffsets
          = {b.target.memory.get32(Target::firstRead), b.target.memory.get32(Target::bigRead)};
        o.left     = {rings->left()[0], rings->left()[1]};
        o.landed   = rings->landedAll().size();
        o.accesses = b.env.accesses;
        return o;
    };

    unsigned compared{};
    unsigned ends{};
    for(int bootAt = -1; bootAt != 13; ++bootAt) {
        for(int failAt = -1; failAt != 13; ++failAt) {
            IntoBench<Env> classic;
            auto const     expected = run(classic, bootAt, failAt, [] {});
            if(bootAt == -1 && failAt == -1) {
                CHECK(expected.end == PassEnd::done && expected.parts[0].bytes == 60
                        && expected.parts[1].bytes == 1000 && expected.accesses == 9,
                      "the pass under test: both rings, nine accesses");
            }
            ends |= 1U << static_cast<unsigned>(expected.end);
            // every list of the pass cut at every length
            for(unsigned list = 0; list != 5; ++list) {
                for(std::size_t length = 0; length != 6; ++length) {
                    IntoBench<BatchEnv> batched;
                    auto const          got = run(batched, bootAt, failAt, [&] {
                        batched.env.most
                          = [first = batched.env.lists, list, length](unsigned    number,
                                                                      std::size_t size) {
                                return number == first + list ? std::min(length, size) : size;
                            };
                    });
                    ++compared;
                    CHECKF(got == expected,
                           "a boot before access %d, access %d failing, list %u cut at %zu: the "
                           "same pass "
                           "(end %d/%d, parts %u+%u/%u+%u, landed %zu/%zu, accesses %u/%u)",
                           bootAt,
                           failAt,
                           list,
                           length,
                           static_cast<int>(got.end),
                           static_cast<int>(expected.end),
                           got.parts[0].bytes,
                           got.parts[1].bytes,
                           expected.parts[0].bytes,
                           expected.parts[1].bytes,
                           got.landed,
                           expected.landed,
                           got.accesses,
                           expected.accesses);
                }
            }
        }
    }
    CHECK(compared == 14 * 14 * 5 * 6, "every combination");
    CHECK(ends
            == ((1U << static_cast<unsigned>(PassEnd::done))
                | (1U << static_cast<unsigned>(PassEnd::reinit))
                | (1U << static_cast<unsigned>(PassEnd::failed))
                | (1U << static_cast<unsigned>(PassEnd::failedAfterData))),
          "and among them every end a pass has but a damaged block");
}

// ---- a core in reset: its memory answers reads with 0 and takes no write, every access acknowledged, and holds its old
// content again behind that; the boot comes to the block much later, or - here - not at all

// What the look shows of a reset. The manual says that the bit is set by a reset and cleared by a read of it, not what it
// does while the reset goes on, nor which is first, the bit or the memory's zeros: the reader must not need to know.
enum class Bit : std::uint8_t {
    again,       // at every look while the reset lasts, and once more behind it
    whileHeld,   // at every look while it lasts; a look in it was the last one that shows it
    once,        // at one look, whatever the reset does behind that
    early,   // at one look, and the memory answers right for `lag` accesses more before it answers with zeros
    late   // at one look, `lag` accesses behind the first zero at the soonest
};

constexpr std::array allBits{Bit::again, Bit::whileHeld, Bit::once, Bit::early, Bit::late};

// An environment that can tell: the look (`resetAt`) shows a reset as `bit` says. The reset lasts `length` accesses from
// access `from` on (counted since arm()); with `faults` its first access fails.
struct ResetEnv {
    static constexpr std::uint32_t resetAt  = 0xE000'EDF0;
    static constexpr unsigned      usualLag = 3;

    uc_log::test::FakeMemory& memory;
    Bit                       bit{Bit::again};
    unsigned                  lag{usualLag};
    bool     lagsBehindLook{};   // Bit::early: `lag` counts from the look that shows it
    unsigned accesses{};
    unsigned from{~0U};
    unsigned length{};
    bool     faults{};
    std::function<void()> before{};   // before every access, the core not in its reset
    std::function<void()>
             looked{};       // at every read of the big ring's write offset, whatever it answers
    bool     seen{};         // the look's bit
    unsigned shownAt{~0U};   // the access of the first look that showed the reset
    unsigned zeros{};        // reads of the memory answered 0 in the reset
    unsigned swallowed{};    // writes that did nothing
    std::chrono::microseconds time{};

    void arm(unsigned at,
             unsigned accessCount,
             bool     firstFails) {
        accesses = 0;
        shownAt  = ~0U;
        from     = at;
        length   = accessCount;
        faults   = firstFails;
    }

    // the access the zeros begin behind
    [[nodiscard]] unsigned zerosFrom() const {
        if(bit != Bit::early) { return from; }
        if(!lagsBehindLook) { return from + lag; }
        return shownAt == ~0U ? ~0U - length : shownAt + lag;   // (no look yet: not begun)
    }

    [[nodiscard]] bool held() const {
        return from != ~0U && accesses > zerosFrom() && accesses - zerosFrom() <= length;
    }

    // the reset and everything the look still has to say of it are over
    [[nodiscard]] bool over() const {
        return from == ~0U || accesses > zerosFrom() + length + (bit == Bit::late ? lag : 0U);
    }

    bool next() {
        ++accesses;
        time += 1us;
        if(from != ~0U && accesses == from + 1 + (bit == Bit::late ? lag : 0U)) { seen = true; }
        if(held()) {
            if(bit == Bit::again) { seen = true; }
        } else if(before) {
            before();
        }
        return !(faults && accesses == from + 1);
    }

    bool read(std::uint32_t        address,
              std::span<std::byte> out) {
        if(!next()) { return false; }
        if(address == resetAt) {
            std::ranges::fill(out, std::byte{});
            bool const shown = std::exchange(seen, false) || (bit == Bit::whileHeld && held());
            if(shown && shownAt == ~0U) { shownAt = accesses; }
            if(bit == Bit::again) { seen = held(); }
            out[0] = static_cast<std::byte>(shown ? 1 : 0);
            return true;
        }
        if(looked && address < Target::bigRead && address + out.size() >= Target::bigRead) {
            looked();
        }
        if(held()) {
            ++zeros;
            std::ranges::fill(out, std::byte{});
            return true;
        }
        for(std::size_t i = 0; i != out.size(); ++i) {
            out[i] = memory.getByte(address + static_cast<std::uint32_t>(i));
        }
        return true;
    }

    bool write(std::uint32_t              address,
               std::span<std::byte const> data) {
        if(!next()) { return false; }
        if(held()) {
            ++swallowed;
        } else {
            memory.putBytes(address, data);
        }
        return true;
    }

    bool writeWord(std::uint32_t address,
                   std::uint32_t value) {
        if(!next()) { return false; }
        if(held()) {
            ++swallowed;
        } else {
            memory.put32(address, value);
        }
        return true;
    }

    std::chrono::microseconds now() {
        time += 1us;
        return time;
    }

    void wait(std::chrono::microseconds d) { time += d; }

    static Access resetLook(std::span<std::byte,
                                      4> out) {
        return Access{.address = resetAt, .out = out, .value = 0};
    }

    bool resetSince(std::span<std::byte const> value) {
        std::array<std::byte, 4> word{};
        if(value.empty()) {
            if(!read(resetAt, word)) { return true; }
            return word[0] != std::byte{};
        }
        return value[0] != std::byte{};
    }
};

static_assert(uc_log::host_rtt::ResetWitness<ResetEnv>);
static_assert(!uc_log::host_rtt::ResetWitness<Env>);

struct ResetBench {
    Target                                   target{};
    ResetEnv                                 env{target.memory};
    std::array<std::byte, 4096>              buffer{};
    std::array<Part, 2>                      parts{};
    std::array<std::vector<std::uint8_t>, 2> got{};
    std::array<std::uint8_t, 2>              next{};
    std::array<std::size_t, 2>               made{};

    std::optional<Rings> open() { return Rings::open(env, Target::base, 3, Target::epoch); }

    void log(std::size_t ring,
             std::size_t count) {
        if(target.produce(ring, next[ring], count)) {
            next[ring] = static_cast<std::uint8_t>(next[ring] + count);
            made[ring] += count;
        }
    }

    PassEnd pass(Rings&     rings,
                 PassBounds bounds = {}) {
        auto const end = rings.readInto(env, buffer, parts, Cap::halfWhenShared, bounds).end;
        for(std::size_t ring = 0; ring != 2; ++ring) {
            for(auto const byte : std::span{buffer}.subspan(parts[ring].at, parts[ring].bytes)) {
                got[ring].push_back(std::to_integer<std::uint8_t>(byte));
            }
        }
        // a reader whose pass met a reset comes back later
        if(end == PassEnd::reset) { env.time += 1ms; }
        return end;
    }

    // what was handed out of ring `ring` is the first bytes logged, each once, in order
    [[nodiscard]] bool inOrder(std::size_t ring) const {
        for(std::size_t i = 0; i != got[ring].size(); ++i) {
            if(got[ring][i] != static_cast<std::uint8_t>(i)) { return false; }
        }
        return got[ring].size() <= made[ring];
    }
};

// What the passes of a case read: both rings whole; both, the time cutting a pass short; one ring that logs on, so that
// the pass goes on for it (Rings::chase) - in a session whose epoch is 0 too, which a reset's zeros look like.
enum class Reads : std::uint8_t { both, cut, chase, chaseEpochZero };

constexpr bool chases(Reads r) { return r == Reads::chase || r == Reads::chaseEpochZero; }

constexpr PassBounds boundsOf(Reads r) {
    return PassBounds{.most     = 4096,
                      .readTime = r == Reads::cut ? std::chrono::microseconds{2}
                                                  : std::chrono::microseconds{}};
}

// A reset at every access of three passes (both round their rings' ends), of every length up to all of them, its first
// access failing or not. The memory is the old boot's again behind it and no boot follows: the session goes on, every
// byte comes out once and in order, and every read offset is written.
void resetKeepsTheSessionOf(Reads    reads,
                            Bit      bit,
                            unsigned lag,
                            bool     behindLook = false) {
    unsigned zeros{};
    unsigned swallowed{};
    unsigned early{};
    unsigned wrong{};
    unsigned ended{};
    unsigned missing{};
    for(unsigned at = 0; at != 40; ++at) {
        for(unsigned length = 1; length != 30; ++length) {
            // (a bit that comes later than the zeros comes before their end)
            if(bit == Bit::late && length <= lag) { continue; }
            for(bool const faults : {false, true}) {
                ResetBench b;
                b.env.bit            = bit;
                b.env.lag            = lag;
                b.env.lagsBehindLook = behindLook;
                if(reads != Reads::chaseEpochZero) { b.target.boot(); }
                auto const bounds = boundsOf(reads);
                auto       rings  = b.open();
                CHECK(rings.has_value()
                        && rings->sessionEpoch() == (reads == Reads::chaseEpochZero ? 0U : 2U),
                      "a fenced session");
                if(!rings) { return; }
                b.log(0, 90);
                b.log(1, 1900);
                CHECK(b.pass(*rings) == PassEnd::done && b.pass(*rings) == PassEnd::done
                        && b.pass(*rings) == PassEnd::done,
                      "read");
                b.env.arm(at, length, faults);
                if(!chases(reads)) { b.log(0, 60); }
                b.log(1, 300);
                std::size_t const most = b.made[1] + 1500;
                if(chases(reads)) {
                    b.env.before = [&b, most] {
                        if(b.made[1] < most) { b.log(1, 100); }
                    };
                }
                std::size_t atLook{};   // what ring 1 had been given when the reader looked last
                b.env.looked = [&b, &atLook] { atLook = b.made[1]; };
                bool over{};
                for(unsigned p = 0; p != 60 && !over; ++p) {
                    if(p == 1 && !b.env.seen && !chases(reads)) { b.log(1, 1500); }
                    if(b.pass(*rings, bounds) == PassEnd::reinit) {
                        ++ended;
                        break;
                    }
                    bool const all = b.got[0].size() >= b.made[0] && b.got[1].size() >= b.made[1];
                    // (a target that logs as the pass ends has more than the pass could see; a look whose list
                    // failed is not used, the pass goes by the one before; a reset that is over within the look's
                    // own list is not seen by the epochs around it: Rings::chase)
                    if(rings->caughtUp()
                       && (chases(reads) ? !faults && length > 1 && b.got[1].size() < atLook
                                         : !all))
                    {
                        ++early;
                    }
                    over = all && rings->caughtUp() && b.env.over();
                }
                // (a write that the reset's last moment swallowed, the epoch behind it read behind the reset, is made
                // again by a pass behind it - which the look's bit may still put off)
                bool last{};
                for(unsigned p = 0; p != 8 && over && !last; ++p) {
                    last = b.pass(*rings) == PassEnd::done;
                }
                if(over && !last) { ++ended; }
                if(!b.inOrder(0) || !b.inOrder(1)) { ++wrong; }
                if(!over
                   || b.target.memory.get32(Target::firstRead) != b.made[0] % Target::firstSize
                   || b.target.memory.get32(Target::bigRead) != b.made[1] % Target::bigSize)
                {
                    ++missing;
                }
                zeros += b.env.zeros;
                swallowed += b.env.swallowed;
            }
        }
    }
    auto const which = static_cast<int>(bit);
    // (an early bit shows in front of every write that could be swallowed)
    CHECKF(zeros > 1000 && (bit == Bit::early || swallowed > 50),
           "bit %d: the resets met reads and writes (%u, %u)",
           which,
           zeros,
           swallowed);
    CHECKF(ended == 0,
           "bit %d: no session ended by a reset that no boot followed (%u)",
           which,
           ended);
    CHECKF(wrong == 0, "bit %d: every byte once and in order (%u runs not)", which, wrong);
    CHECKF(missing == 0,
           "bit %d: all of them, and the read offsets behind them (%u runs not)",
           which,
           missing);
    // (a look that is behind the zeros of the offsets says nothing of them yet: the pass behind it does)
    CHECKF(bit == Bit::late || early == 0,
           "bit %d: caught up only with everything read (%u times not)",
           which,
           early);
}

// CPU-bound and slow under the sanitizers: one case per kind of read, side by side under "ctest -j".
void resetKeepsTheSessionReading(Reads reads) {
    for(auto const bit : allBits) {
        // (zeros in a session whose epoch is 0, and nothing shown behind them yet: nothing tells them from its own)
        if(reads == Reads::chaseEpochZero && bit == Bit::late) { continue; }
        resetKeepsTheSessionOf(reads, bit, ResetEnv::usualLag);
    }
    // the zeros right behind the look that shows the reset, and as late as Rings::resetQuiet allows: a pass that
    // is still quiet makes two accesses, and two passes are
    for(unsigned const lag : {0U, 4U}) { resetKeepsTheSessionOf(reads, Bit::early, lag, true); }
    // (the same from the reset's beginning, the look anywhere in between)
    resetKeepsTheSessionOf(reads, Bit::early, 5);
}

void resetKeepsTheSessionBoth() { resetKeepsTheSessionReading(Reads::both); }

void resetKeepsTheSessionCut() { resetKeepsTheSessionReading(Reads::cut); }

void resetKeepsTheSessionChase() { resetKeepsTheSessionReading(Reads::chase); }

void resetKeepsTheSessionEpochZero() { resetKeepsTheSessionReading(Reads::chaseEpochZero); }

// a reset that is over shows once: the passes wait for what its memory may still do, none lost for it
void resetShowsOnce() {
    ResetBench b;
    b.target.boot();
    auto rings = b.open();
    if(!rings) { return; }
    b.log(1, 40);
    b.env.seen = true;
    unsigned passes{};
    while(b.pass(*rings) == PassEnd::reset && passes != 10) { ++passes; }
    CHECK(b.got[1].size() == 40 && passes >= 1 && passes <= 4, "read a few milliseconds later");
}

// The same with a boot `behind` accesses after the reset's end: told once, the old boot's bytes are its first ones in
// order, and the next session has every byte of the new boot once. The boot between two passes, or right there, inside
// one: read offsets of the old boot land in the new block then.
void resetThenBootOf(Reads reads,
                     bool  insideAPass,
                     Bit   bit) {
    unsigned wrong{};
    unsigned untold{};
    unsigned twice{};
    unsigned newWrong{};
    for(unsigned at = 0; at != 24; ++at) {
        for(unsigned length = 1; length != 24; ++length) {
            if(bit == Bit::late && length <= ResetEnv::usualLag) { continue; }
            for(unsigned behind = 0; behind != 12; ++behind) {
                ResetBench b;
                b.env.bit = bit;
                b.target.boot();
                auto rings = b.open();
                if(!rings) { return; }
                if(!chases(reads)) { b.log(0, 60); }
                b.log(1, 300);
                b.env.arm(at, length, behind % 2 == 0);
                unsigned   boots{};
                bool       booted{};
                auto const boot = [&] {
                    if(booted || b.env.accesses <= b.env.zerosFrom() + length + behind) { return; }
                    booted = true;
                    b.target.boot();
                    CHECK(b.target.produce(1, 200, 9), "the new boot logs");
                };
                b.env.before = [&] {
                    if(insideAPass) { boot(); }
                    if(!booted && chases(reads) && b.made[1] < 1500) { b.log(1, 100); }
                };
                std::size_t newBytes{};
                bool        fresh = true;
                for(unsigned p = 0; p != 60; ++p) {
                    if(!insideAPass) { boot(); }
                    auto const end = b.pass(*rings, boundsOf(reads));
                    if(boots != 0) {
                        for(auto const byte :
                            std::span{b.buffer}.subspan(b.parts[1].at, b.parts[1].bytes))
                        {
                            fresh = fresh && std::to_integer<std::uint8_t>(byte) == 200 + newBytes;
                            ++newBytes;
                        }
                    }
                    if(end == PassEnd::reinit) {
                        ++boots;
                        if(boots == 1 && (!b.inOrder(0) || !b.inOrder(1))) { ++wrong; }
                        rings = b.open();
                        CHECK(rings.has_value(), "the next session");
                        if(!rings) { return; }
                    }
                }
                if(boots == 0) { ++untold; }
                if(boots > 1) { ++twice; }
                if(!fresh || newBytes != 9) { ++newWrong; }
            }
        }
    }
    auto const which = static_cast<int>(bit);
    CHECKF(untold == 0, "bit %d: every boot is told (%u not)", which, untold);
    CHECKF(twice == 0, "bit %d: and once (%u more often)", which, twice);
    CHECKF(wrong == 0,
           "bit %d: the old boot's bytes once and in order (%u runs not)",
           which,
           wrong);
    CHECKF(newWrong == 0, "bit %d: every byte of the new boot once (%u runs not)", which, newWrong);
}

// (cases side by side, as resetKeepsTheSession's)
void resetThenBootReading(Reads reads,
                          bool  insideAPass) {
    for(auto const bit : allBits) { resetThenBootOf(reads, insideAPass, bit); }
}

void resetThenBootBoth() { resetThenBootReading(Reads::both, false); }

void resetThenBootBothInside() { resetThenBootReading(Reads::both, true); }

void resetThenBootCut() { resetThenBootReading(Reads::cut, false); }

void resetThenBootCutInside() { resetThenBootReading(Reads::cut, true); }

void resetThenBootChase() { resetThenBootReading(Reads::chase, false); }

void resetThenBootChaseInside() { resetThenBootReading(Reads::chase, true); }

// a session opened while the core is in its reset: not on the zeros, but on the block as it is behind them - whoever
// looked at the core before, and took the bit
void resetAtOpenOf(Bit  bit,
                   bool taken) {
    unsigned wrong{};
    for(unsigned at = 0; at != 12; ++at) {
        for(unsigned length = bit == Bit::late ? ResetEnv::usualLag + 1 : 1; length != 16; ++length)
        {
            ResetBench b;
            b.env.bit = bit;
            b.target.boot();
            b.log(1, 40);
            b.env.arm(at, length, false);
            if(taken) {
                b.env.accesses = at + 1;
                static_cast<void>(b.env.resetSince({}));
            }
            // (none on zeros whose bit was taken: asked again)
            auto rings = b.open();
            for(unsigned p = 0; p != 3 && !rings; ++p) { rings = b.open(); }
            for(unsigned p = 0; rings && p != 20 && b.got[1].empty(); ++p) {
                static_cast<void>(b.pass(*rings));
            }
            if(!rings || rings->sessionEpoch() != 2 || b.got[1].size() != 40 || !b.inOrder(1)
               || rings->reinitSeen())
            {
                ++wrong;
            }
            if(rings) {
                std::optional<std::size_t> written{0U};
                for(unsigned p = 0; p != 60 && written == std::size_t{0}; ++p) {
                    written = rings->write(b.env, 0, std::array<std::byte, 3>{});
                    b.env.time += 1ms;
                }
                CHECK(written == std::size_t{3}, "and its down ring takes bytes");
            }
        }
    }
    CHECKF(wrong == 0,
           "bit %d: the session is the block's, whatever the reset met (%u not)",
           static_cast<int>(bit),
           wrong);
}

void resetAtOpen() {
    for(auto const bit : allBits) {
        for(bool const taken : {false, true}) { resetAtOpenOf(bit, taken); }
    }
    // it shows, and lasts ten milliseconds and more: the open waits for its end
    for(auto const bit : allBits) {
        ResetBench b;
        b.env.bit = bit;
        b.target.boot();
        b.env.arm(0, 40, false);
        CHECK(b.open().has_value() && b.env.zeros > 20, "opened at the first asking");
    }
    // zeros that no look explains, for good: no block there, and whoever asked hears it soon
    {
        ResetBench b;
        b.env.bit = Bit::once;
        b.target.boot();
        b.env.arm(0, 1'000'000, false);
        b.env.accesses  = 1;
        auto const from = b.env.time;
        CHECK(!b.open().has_value() && b.env.time - from <= Rings::resetQuiet + 2ms,
              "no block, said at once");
    }
    // held for good: no session on zeros, nothing written, and an end to the open
    for(auto const bit : allBits) {
        ResetBench b;
        b.env.bit = bit;
        b.target.boot();
        b.env.arm(0, 1'000'000, false);
        auto const from = b.env.time;
        CHECK(!b.open().has_value() && b.env.swallowed == 0
                && b.env.time - from <= Rings::epochSettle + 10ms,
              "no session in a reset that does not end");
    }
    // an epoch that stayed odd, a reset while the unread bytes are skipped: no offset written from zeros
    for(auto const bit : allBits) {
        unsigned wrong{};
        for(unsigned at = 0; at != 400; ++at) {
            ResetBench b;
            b.env.bit = bit;
            b.target.memory.put32(Target::epoch, 3);
            b.log(1, 40);
            b.env.arm(at, 2, false);
            auto rings = b.open();
            if(!rings && b.target.memory.get32(Target::bigRead) != 0) { ++wrong; }
            if(!rings) { continue; }
            // (a write of it the reset swallowed: the first passes make it again)
            for(unsigned p = 0; p != 8; ++p) { static_cast<void>(b.pass(*rings)); }
            if(rings->staleSkipped() != 40U || !b.got[1].empty()
               || b.target.memory.get32(Target::bigRead) != 40)
            {
                ++wrong;
            }
        }
        CHECKF(wrong == 0,
               "bit %d: skipped whole, or no session (%u not)",
               static_cast<int>(bit),
               wrong);
    }
    // a boot between that skip's read and its write: the offset lands in the new boot's block, and is put back
    unsigned met{};
    unsigned left{};
    for(unsigned at = 0; at != 400; ++at) {
        ResetBench b;
        b.target.memory.put32(Target::epoch, 3);
        b.log(1, 40);
        unsigned n{};
        b.env.before = [&] {
            if(n++ == at) { b.target.boot(); }
        };
        auto rings = b.open();
        if(!rings || rings->staleSkipped() != 40U) { continue; }
        if(b.target.memory.get32(Target::epoch) == 3) { continue; }
        ++met;
        static_cast<void>(b.pass(*rings));
        if(b.target.memory.get32(Target::bigRead) != 0) { ++left; }
    }
    CHECKF(met != 0 && left == 0, "the new boot's read offset is 0 (%u of %u not)", left, met);
}

// A pass whose read offset the reset's last moment swallowed, the epoch behind it right again: the session goes on and
// finds it - and so does the next one on the same boot, where nobody was left to read for in between.
void swallowedAcrossSessions() {
    for(auto const bit : allBits) {
        unsigned met{};
        unsigned twice{};
        for(unsigned at = 0; at != 12; ++at) {
            for(unsigned length = 1; length != 4; ++length) {
                ResetBench b;
                b.env.bit = bit;
                b.target.boot();
                auto rings = b.open();
                if(!rings) { return; }
                b.log(1, 300);
                b.env.arm(at, length, false);
                static_cast<void>(b.pass(*rings));
                if(b.got[1].size() != 300 || b.target.memory.get32(Target::bigRead) == 300) {
                    continue;
                }
                ++met;
                auto next = b.open();
                for(unsigned p = 0; p != 10 && !next; ++p) { next = b.open(); }
                CHECK(next.has_value(), "the next session");
                if(!next) { return; }
                next->goOnFrom(*rings);
                b.log(1, 50);
                for(unsigned p = 0; p != 12; ++p) { static_cast<void>(b.pass(*next)); }
                if(!b.inOrder(1) || b.got[1].size() != 350) { ++twice; }
            }
        }
        CHECKF((met != 0 || bit == Bit::early) && twice == 0,
               "bit %d: every byte once across the sessions (%u of %u not)",
               static_cast<int>(bit),
               twice,
               met);
    }
    // another boot's, or another block's: nothing of it is taken over
    ResetBench b;
    b.target.boot();
    auto rings = b.open();
    b.log(1, 300);
    if(!rings) { return; }
    static_cast<void>(b.pass(*rings));
    b.target.boot();
    CHECK(b.target.produce(1, 0, 20), "the new boot logs");
    auto next = b.open();
    if(!next) { return; }
    next->goOnFrom(*rings);
    b.got  = {};
    b.made = {0, 20};
    CHECK(b.pass(*next) == PassEnd::done && b.got[1].size() == 20 && b.inOrder(1),
          "the new boot's bytes, its read offset its own");
}

// What a session takes over from the one before (Rings::goOnFrom): a read offset that one wrote and the target never
// took - only where both are on the same block of the same boot -, and the time in which nothing is believed, always.
void sessionTakenOver() {
    enum class Other : std::uint8_t { nothing, epochAddress, block, count };
    for(auto const other : {Other::nothing, Other::epochAddress, Other::block, Other::count}) {
        ResetBench b;
        b.target.boot();
        auto rings = b.open();
        if(!rings) { return; }
        b.log(0, 40);
        CHECK(b.pass(*rings) == PassEnd::done && b.got[0].size() == 40, "handed out");
        auto& memory = b.target.memory;
        memory.put32(Target::firstRead, 0);   // (its write never reached the memory)
        std::uint32_t block = Target::base;
        std::uint32_t epoch = Target::epoch;
        switch(other) {
        case Other::nothing: break;
        case Other::epochAddress:
            epoch = Target::epoch + 8;
            memory.put32(epoch, memory.get32(Target::epoch));
            break;
        case Other::block:
            block = Target::base + 0x280;
            for(std::uint32_t i = 0; i != Block::bytesFor(3); ++i) {
                memory.putByte(block + i, memory.getByte(Target::base + i));
            }
            break;
        case Other::count:   // (the second up ring is a down ring now)
            memory.put32(Target::base + Block::upCountAt, 1);
            memory.put32(Target::base + Block::downCountAt, 2);
            break;
        }
        auto next = Rings::open(b.env, block, 3, epoch);
        CHECK(next.has_value(), "the next session");
        if(!next) { return; }
        next->goOnFrom(*rings);
        b.got = {};
        for(unsigned p = 0; p != 4; ++p) { static_cast<void>(b.pass(*next)); }
        CHECKF(b.got[0].size() == (other == Other::nothing ? 0U : 40U),
               "session %d: handed out once on the same boot, another's bytes all (%zu)",
               static_cast<int>(other),
               b.got[0].size());
    }
    {
        // one that skipped its unread bytes wrote the offsets itself: its own are the last ones
        ResetBench b;
        b.target.memory.put32(Target::epoch, 3);
        b.log(0, 40);
        auto rings = b.open();
        if(!rings) { return; }
        b.log(0, 20);
        CHECK(b.pass(*rings) == PassEnd::done && b.got[0].size() == 20, "behind the skipped ones");
        b.log(0, 10);
        auto next = b.open();
        CHECK(next.has_value() && next->staleSkipped() == 10U, "skipped again");
        if(!next) { return; }
        next->goOnFrom(*rings);
        b.target.memory.put32(Target::firstRead, 60);   // (the skip's write never reached it)
        b.got = {};
        for(unsigned p = 0; p != 4; ++p) { static_cast<void>(b.pass(*next)); }
        CHECK(b.got[0].empty() && b.target.memory.get32(Target::firstRead) == 70,
              "skipped once: not handed out, the offset written again");
    }
    // a reset shown to the one before: the next one waits it out, on another boot too, and without an epoch
    enum class Then : std::uint8_t { sameBoot, anotherBoot, noEpoch };
    for(auto const then : {Then::sameBoot, Then::anotherBoot, Then::noEpoch}) {
        ResetBench b;
        b.target.boot();
        auto const epoch = then == Then::noEpoch ? std::nullopt : std::optional{Target::epoch};
        auto       rings = Rings::open(b.env, Target::base, 3, epoch);
        if(!rings) { return; }
        rings->resetShown(b.env.time);
        if(then == Then::anotherBoot) { b.target.boot(); }
        b.log(0, 40);
        auto next = Rings::open(b.env, Target::base, 3, epoch);
        if(!next) { return; }
        next->goOnFrom(*rings);
        CHECKF(b.pass(*next) == PassEnd::reset && b.got[0].empty(),
               "then %d: nothing is believed yet",
               static_cast<int>(then));
        b.env.time += Rings::resetQuiet;
        CHECKF(b.pass(*next) == PassEnd::done && b.got[0].size() == 40,
               "then %d: and then it is",
               static_cast<int>(then));
    }
    // which is what its zeros need: they come behind the look somebody took, at any access of the first pass
    unsigned wrong{};
    for(unsigned at = 0; at != 12; ++at) {
        ResetBench b;
        b.env.bit = Bit::once;
        b.target.boot();
        auto rings = Rings::open(b.env, Target::base, 3);
        if(!rings) { return; }
        b.log(1, 200);
        rings->resetShown(b.env.time);
        auto next = Rings::open(b.env, Target::base, 3);
        if(!next) { return; }
        next->goOnFrom(*rings);
        b.env.arm(at, 4, false);
        b.env.seen = false;   // (the look was somebody else's)
        static_cast<void>(b.pass(*next));
        b.env.from = ~0U;   // (the zeros are over before the quiet time is)
        for(unsigned p = 0; p != 12; ++p) { static_cast<void>(b.pass(*next)); }
        if(b.got[1].size() != 200 || !b.inOrder(1)) { ++wrong; }
    }
    CHECKF(wrong == 0, "without an epoch: no zeros as log (%u of 12)", wrong);
}

// A core held in its reset for good: no pass hands anything out, writes anything or ends the session; let go again, the
// session goes on.
void heldForGood() {
    for(auto const bit : allBits) {
        ResetBench b;
        b.env.bit = bit;
        b.target.boot();
        auto rings = b.open();
        if(!rings) { return; }
        b.log(1, 300);
        b.env.arm(0, 30'000, false);
        unsigned others{};
        while(b.env.accesses < 20'000) {
            auto const end = b.pass(*rings);
            if(end != PassEnd::reset && end != PassEnd::failed) { ++others; }
        }
        CHECKF(others <= 1 && b.got[1].empty() && b.env.swallowed == 0,
               "bit %d: nothing but waiting (%u passes not)",
               static_cast<int>(bit),
               others);
        b.env.accesses = 40'000;
        for(unsigned p = 0; p != 10; ++p) { static_cast<void>(b.pass(*rings)); }
        CHECK(b.got[1].size() == 300 && b.inOrder(1), "and every byte behind it");
    }
}

// 0 is an epoch a boot can have: two of the 2^32 values a power-on can leave make it (RttEpoch.hpp). Told from a reset's
// zeros by standing still.
void bootWithEpochZero() {
    ResetBench b;
    b.target.memory.put32(Target::epoch, 0xFFFF'FFFEU);
    auto rings = b.open();
    CHECK(rings.has_value() && rings->sessionEpoch() == 0xFFFF'FFFEU,
          "the last epoch before the wrap");
    if(!rings) { return; }
    b.log(1, 100);
    CHECK(b.pass(*rings) == PassEnd::done && b.got[1].size() == 100, "read");
    b.target.boot();
    b.target.memory.put32(Target::epoch, 0);
    CHECK(b.target.produce(1, 0, 20), "the new boot logs");
    unsigned passes{};
    while(b.pass(*rings) == PassEnd::reset && passes != 10) { ++passes; }
    CHECK(rings->reinitSeen() && passes <= 5, "a boot, a few milliseconds later");
    rings = b.open();
    CHECK(rings.has_value() && rings->sessionEpoch() == 0, "and the next session is its");
    if(!rings) { return; }
    b.got  = {};
    b.made = {0, 20};
    CHECK(b.pass(*rings) == PassEnd::done && b.got[1].size() == 20 && b.inOrder(1),
          "with its bytes");
}

// Zeros of a reset whose look somebody else took, and the same again long after: the epoch read right in between tells
// them from a boot whose epoch is 0 - neither ends the session. (Zeros in the bytes themselves only the look tells.)
void zerosFarApart() {
    for(auto const reads : {Reads::both, Reads::cut, Reads::chase}) {
        unsigned zeros{};
        unsigned wrong{};
        for(unsigned at = 0; at != 24; ++at) {
            ResetBench b;
            b.env.bit = Bit::late;
            b.target.boot();
            auto rings = b.open();
            if(!rings) { return; }
            bool ended{};
            for(unsigned reset = 0; reset != 4; ++reset) {
                b.log(1, 300);
                b.env.arm(at, 1, false);
                for(unsigned p = 0; p != 12; ++p) {
                    ended = b.pass(*rings, boundsOf(reads)) == PassEnd::reinit || ended;
                    // (the look is taken as soon as the zeros are over)
                    if(b.env.accesses > at + 1) { b.env.from = ~0U; }
                    b.env.seen = false;
                }
                b.env.time += 1s;
            }
            zeros += b.env.zeros;
            if(ended || b.got[1].size() != b.made[1]) { ++wrong; }
        }
        CHECKF(zeros > 20 && wrong == 0,
               "no boot, as many bytes as were logged (%u not, %u zeros read)",
               wrong,
               zeros);
    }
    // a pass's read offset swallowed, a reset at the look at the epoch the next pass makes for it, one more behind the
    // pass that found the session's there and wrote the offset again: two zeros, that epoch between them
    unsigned met{};
    unsigned wrong{};
    for(unsigned at = 0; at != 12; ++at) {
        for(unsigned second = 0; second != 12; ++second) {
            for(unsigned third = 0; third != 16; ++third) {
                if(third == second) { continue; }   // (the same look again: nothing between)
                ResetBench b;
                b.env.bit = Bit::late;
                b.target.boot();
                auto rings = b.open();
                if(!rings) { return; }
                b.log(1, 100);   // (an offset that is not where a boot puts it)
                static_cast<void>(b.pass(*rings));
                b.log(1, 200);
                bool       ended{};
                auto const passAt = [&](unsigned access) {
                    b.env.arm(access, 1, false);
                    ended      = b.pass(*rings) == PassEnd::reinit || ended;
                    b.env.seen = false;   // (somebody else's look had it)
                    b.env.time += Rings::resetQuiet;
                };
                passAt(at);
                if(b.env.swallowed != 1 || b.got[1].size() != 300) { continue; }
                passAt(second);
                if(ended) { ++wrong; }   // (one zero is no boot)
                if(b.env.zeros != 1 || b.target.memory.get32(Target::bigRead) == 300) { continue; }
                b.log(1, 20);
                passAt(third);
                if(b.env.zeros == 2) { ++met; }
                b.env.from = ~0U;
                for(unsigned p = 0; p != 6; ++p) {
                    ended = b.pass(*rings) == PassEnd::reinit || ended;
                }
                if(ended || b.got[1].size() != 320) { ++wrong; }
            }
        }
    }
    CHECKF(met > 5 && wrong == 0,
           "no boot, as many bytes as were logged (%u not, all three met %u times)",
           wrong,
           met);
}

// A power-on: the memory is noise until the boot's init wrote it, the epoch counts on from what it finds.
void powerOn() {
    std::uint32_t noise = 0x1234'5679U;
    for(unsigned round = 0; round != 200; ++round) {
        ResetBench b;
        b.target.boot();
        auto rings = b.open();
        if(!rings) { return; }
        b.log(0, 60);
        b.log(1, 300);
        if(round % 2 == 0) { static_cast<void>(b.pass(*rings)); }
        std::array<std::uint32_t, 25> block{};
        for(std::size_t i = 0; i != block.size(); ++i) {
            auto const at = Target::base + static_cast<std::uint32_t>(4 * i);
            block[i]      = b.target.memory.get32(at);
            noise         = (noise * 1'664'525U) + 1'013'904'223U;
            b.target.memory.put32(at, noise);
        }
        noise = (noise * 1'664'525U) + 1'013'904'223U;
        b.target.memory.put32(Target::epoch, noise);
        auto const had = b.got;
        for(unsigned p = 0; p != 3; ++p) { static_cast<void>(b.pass(*rings)); }
        CHECK(b.got == had, "nothing of the noise is log");
        CHECK(!b.open().has_value(), "nor a block to open");
        for(std::size_t i = 0; i != block.size(); ++i) {
            b.target.memory.put32(Target::base + static_cast<std::uint32_t>(4 * i), block[i]);
        }
        b.target.boot();
        CHECK(b.target.produce(1, 0, 20), "the boot logs");
        for(unsigned p = 0; p != 6 && !rings->reinitSeen(); ++p) {
            static_cast<void>(b.pass(*rings));
        }
        CHECK(rings->reinitSeen() && b.got == had, "a boot");
        rings  = b.open();
        b.got  = {};
        b.made = {0, 20};
        CHECK(rings.has_value() && b.pass(*rings) == PassEnd::done && b.got[1].size() == 20
                && b.inOrder(1),
              "read whole");
    }
}

// bytes for the target while its core is in a reset: none taken on zeros, taken behind it
void resetAtADownWrite() {
    for(auto const bit : {Bit::again, Bit::whileHeld, Bit::once}) {
        for(unsigned at = 0; at != 4; ++at) {
            ResetBench b;
            b.env.bit = bit;
            b.target.boot();
            auto rings = b.open();
            if(!rings) { return; }
            std::array<std::byte, 3> const some{std::byte{1}, std::byte{2}, std::byte{3}};
            CHECK(rings->write(b.env, 0, some) == std::size_t{3}, "taken");
            b.env.arm(at, 4, false);
            b.env.accesses  = at + 1;
            auto const none = rings->write(b.env, 0, some);
            CHECK(none == std::size_t{0} && b.env.swallowed == 0, "none in the reset");
            b.env.accesses = 100;
            b.env.time += 10ms;
            auto taken = rings->write(b.env, 0, some);
            if(taken == std::size_t{0}) {
                b.env.time += 10ms;
                taken = rings->write(b.env, 0, some);
            }
            CHECK(taken == std::size_t{3} && b.target.rtt.consume(0).size() == 6,
                  "behind it, the ones before kept");
        }
    }
    // It shows while the memory still answers right, to the write's look or to a pass in front of it: what a write put
    // into the ring now would be lost in the zeros behind it.
    for(bool const inFront : {false, true}) {
        ResetBench b;
        b.env.bit = Bit::early;
        b.target.boot();
        auto rings = b.open();
        if(!rings) { return; }
        b.env.arm(0, 40, false);
        if(inFront) { CHECK(b.pass(*rings) == PassEnd::reset, "the pass has the look"); }
        CHECK(rings->write(b.env, 0, std::array<std::byte, 3>{}) == std::size_t{0}
                && b.env.swallowed == 0,
              "nothing written");
        b.env.accesses = 100;
        b.env.time += 10ms;
        CHECK(rings->write(b.env, 0, std::array<std::byte, 3>{}) == std::size_t{3},
              "but behind it");
    }
    // the look a write took is the passes' too: no byte out of the zeros behind it
    unsigned wrong{};
    for(unsigned at = 0; at != 3; ++at) {
        for(unsigned length = 1; length != 8; ++length) {
            ResetBench b;
            b.env.bit = Bit::early;
            b.target.boot();
            auto rings = b.open();
            if(!rings) { return; }
            b.log(1, 300);
            b.env.arm(at, length, false);
            auto const none = rings->write(b.env, 0, std::array<std::byte, 3>{});
            for(unsigned p = 0; p != 12; ++p) { static_cast<void>(b.pass(*rings)); }
            if(none != std::size_t{0} || b.got[1].size() != 300 || !b.inOrder(1)) { ++wrong; }
        }
    }
    CHECKF(wrong == 0, "every byte once behind a write that met the reset (%u not)", wrong);
}

// an epoch odd at the open: the block is read again once it is even - what stood there before was not this boot's
void blockBehindTheEpoch() {
    Bench b;
    b.target.memory.put32(Target::epoch, 7);
    b.target.memory.put32(Target::base + Block::descriptorAt(1) + Block::sizeField, 1024);
    b.env.before = [&](unsigned access) {
        if(access == 3) {
            b.target.memory.put32(Target::base + Block::descriptorAt(1) + Block::sizeField,
                                  Target::bigSize);
            b.target.memory.put32(Target::epoch, 8);
        }
        return true;
    };
    auto const rings = b.open();
    CHECK(rings.has_value() && rings->sessionEpoch() == 8 && rings->up()[1].size == Target::bigSize,
          "the rings as the boot left them, not as they were before it");
}

// a session without an epoch: the bytes and the offsets, no epoch read
void intoUnfenced() {
    IntoBench<BatchEnv> b;
    auto                rings = b.open(false);
    if(!rings) { return; }
    CHECK(b.target.produce(0, 0, 10) && b.target.produce(1, 20, 30), "bytes in both rings");
    CHECK(b.pass(*rings).end == PassEnd::done && b.parts[0].bytes == 10 && b.parts[1].bytes == 30
            && b.env.accesses == 5,
          "the block, two rings' bytes, two offsets: five accesses");
    CHECK(b.target.memory.get32(Target::firstRead) == 10
            && b.target.memory.get32(Target::bigRead) == 30,
          "both offsets written");
    // a block that is gone reads nothing
    b.target.memory.put32(Target::base, 0);
    CHECK(b.pass(*rings).end == PassEnd::done && !rings->state().there && b.parts[0].bytes == 0,
          "no id: nothing read, said in state()");
}

// The pace of a pass's next group (Rings::paced): what 64 bits say, in 32 bits where the product fits and in 64 where it
// does not - at the edges of the 32-bit form and far past them.
void intoPaced() {
    using std::chrono::microseconds;
    auto const wide = [](std::uint64_t read, std::int64_t left, std::int64_t gone) {
        return static_cast<std::uint32_t>(std::min<std::uint64_t>(
          (read * static_cast<std::uint64_t>(std::max<std::int64_t>(left, 0)))
            / static_cast<std::uint64_t>(std::max<std::int64_t>(gone, 1)),
          0xFFFF'FFFFU));
    };
    bool same = true;
    // (0x2'0000 and up times 0xFFFF are past 32 bits: the 32-bit form must not be taken there)
    // (0x1'0001 to 0x1'FFFF times 0xFFFF are past 32 bits too: either side of the 32-bit form's edge)
    std::array<std::uint32_t, 13> const reads = {0,
                                                 1,
                                                 1023,
                                                 1024,
                                                 4096,
                                                 0xFFFF,
                                                 0x1'0000,
                                                 0x1'8000,
                                                 0x1'FFFF,
                                                 0x2'0000,
                                                 0xF'FFFF,
                                                 0x10'0000,
                                                 0xFFFF'FFFF};
    std::array<std::int64_t, 12> const  times = {-5,
                                                 0,
                                                 1,
                                                 999,
                                                 4000,
                                                 0xFFFF,
                                                 0x1'0000,
                                                 0x1'8000,
                                                 0x1'FFFF,
                                                 1'000'000,
                                                 0xFFFF'FFFF,
                                                 0x1'0000'0000};
    for(auto const read : reads) {
        for(auto const left : times) {
            for(auto const gone : times) {
                same = same
                    && Rings::paced(read, microseconds{left}, microseconds{gone})
                         == wide(read, left, gone);
            }
        }
    }
    CHECK(same, "every read x time left x time gone: the 64-bit quotient (capped at 32 bits)");
    CHECK(Rings::paced(1024, 1000us, 3000us) == 341, "1 KiB in 3 ms: 341 B in the 1 ms left");
}

// readInto's groups at the pace so far: what the time left reads at it, the time gone the divisor - a pass whose first
// group took 2 ms of 8 reads three times as much in the 6 ms left, in one more group.
void intoPacedGroups() {
    static constexpr std::uint32_t                         base  = 0x2000'0000;
    static constexpr std::uint32_t                         epoch = base + 0x380;
    static constexpr std::array<uc_log::test::RingSpec, 1> up{
      uc_log::test::RingSpec{.buffer = base + 0x400, .size = 4096}
    };
    std::array<std::byte, 0x1400> ram{};
    uc_log::test::FakeMemory      memory{ram, base};
    uc_log::test::FakeRttBlock    rtt{memory, base, up};
    BatchEnv                      env{memory};
    rtt.reinit(epoch);
    auto rings = Rings::open(env, base, 1, std::optional<std::uint32_t>{epoch});
    CHECK(rings.has_value(), "opened");
    if(!rings) { return; }
    std::array<std::byte, 4096> buffer{};
    std::array<Part, 1>         parts{};
    CHECK(rtt.produce(0, std::vector<std::byte>(4000, std::byte{0x5A})), "4000 bytes in the ring");
    env.accessTime = 1ms;   // the block 1 ms, the first group 1 ms: 2 ms gone, 6 ms left
    env.reset();
    env.lists      = 0;
    auto const end = rings->readInto(env,
                                     buffer,
                                     parts,
                                     Cap::halfWhenShared,
                                     PassBounds{.most = 4096, .readTime = 8ms});
    CHECK(end.end == PassEnd::done && !end.byTime && parts[0].bytes == 4000,
          "all of it, within the time");
    CHECK(env.lists == 4,
          "the block, the first group, one group of the other 2 976 bytes, the offsets");
}

}   // namespace

int main(int    argc,
         char** argv) {
    return uc_log::test::run(argc,
                             argv,
                             {
                               {                       "stream",                        stream},
                               {                     "downRing",                      downRing},
                               {                    "notABlock",                     notABlock},
                               {                          "cap",                           cap},
                               {              "bootInsideAPass",               bootInsideAPass},
                               {            "bootBetweenPasses",             bootBetweenPasses},
                               {                     "oddEpoch",                      oddEpoch},
                               {                     "failures",                      failures},
                               {                   "allotments",                    allotments},
                               {                   "intoStream",                    intoStream},
                               {             "intoTakesTheRing",              intoTakesTheRing},
                               {                   "intoByTime",                    intoByTime},
                               {                   "intoInTurn",                    intoInTurn},
                               {                    "intoChase",                     intoChase},
                               {                     "intoBoot",                      intoBoot},
                               {                 "intoFailures",                  intoFailures},
                               {         "batchedEqualsClassic",          batchedEqualsClassic},
                               {     "resetKeepsTheSessionBoth",      resetKeepsTheSessionBoth},
                               {      "resetKeepsTheSessionCut",       resetKeepsTheSessionCut},
                               {    "resetKeepsTheSessionChase",     resetKeepsTheSessionChase},
                               {"resetKeepsTheSessionEpochZero", resetKeepsTheSessionEpochZero},
                               {               "resetShowsOnce",                resetShowsOnce},
                               {            "resetThenBootBoth",             resetThenBootBoth},
                               {      "resetThenBootBothInside",       resetThenBootBothInside},
                               {             "resetThenBootCut",              resetThenBootCut},
                               {       "resetThenBootCutInside",        resetThenBootCutInside},
                               {           "resetThenBootChase",            resetThenBootChase},
                               {     "resetThenBootChaseInside",      resetThenBootChaseInside},
                               {                  "resetAtOpen",                   resetAtOpen},
                               {      "swallowedAcrossSessions",       swallowedAcrossSessions},
                               {             "sessionTakenOver",              sessionTakenOver},
                               {                "zerosFarApart",                 zerosFarApart},
                               {                  "heldForGood",                   heldForGood},
                               {            "bootWithEpochZero",             bootWithEpochZero},
                               {                      "powerOn",                       powerOn},
                               {            "resetAtADownWrite",             resetAtADownWrite},
                               {          "blockBehindTheEpoch",           blockBehindTheEpoch},
                               {                 "intoUnfenced",                  intoUnfenced},
                               {                    "intoPaced",                     intoPaced},
                               {              "intoPacedGroups",               intoPacedGroups},
    });
}
