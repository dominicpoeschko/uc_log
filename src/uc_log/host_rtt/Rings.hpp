#pragma once
// RTT from the host's side: a target's up rings read and its down rings written through plain memory accesses, by
// whoever has them - the printer through a J-Link, a debug probe on its own wires. One algorithm for both, with no
// allocation, no exception and no clock of its own: what it needs of its surroundings is an Environment.
//
// The rule it keeps: an up ring's read offset moves only past bytes the caller holds. Read the ring's offsets, copy
// what is there, write the read offset back. Whoever stops reading leaves every byte not taken in the target's ring.
//
// And the fence against a boot nobody announced (uc_log/detail/RttEpoch.hpp): the RTT epoch is read before and after
// every read-offset write. A boot seen before the write skips it; one between that read and the write lets the old
// boot's offset land in the new boot's block - the read after the write sees the boot, finds the offset there and puts
// it back to 0 (landed()). A pass that met a boot hands out nothing: old bytes may be torn, new ones belong to the next
// session.
//
// Two ways through a pass. readAll() makes one access after the other, a ring at a time, into a buffer a ring.
// readInto() is for a reader whose every step costs more than its bytes (a debug probe: a burst of its wire a step):
// it takes what the rings hold into one buffer and hands its accesses over as lists - everything between two of the
// pass's decisions as one list, which an environment with batch() carries out in as few steps as it can. Its three
// decisions, in this order, and nothing of a later one is asked for before the earlier one is made:
//   D1  the block's header and descriptors, read: the offsets are inside their rings, and how much of each ring the
//       pass takes;
//   D2  the epoch read behind the last data read is the session's - else nothing is written;
//   D3  the epoch read behind the read-offset writes is the session's - else the pass's bytes are dropped and every
//       read offset that landed in the new boot's block is put back.
// Between D2's read and D3's lie all the pass's read-offset writes, so any of them can have landed, not only the last.
//
// A reset is not a boot yet. While a chip is held in reset its memory can answer reads with 0 and swallow writes, every
// access acknowledged, and hold its old content again behind that - until the boot's init gets to the block much
// later. An epoch read as 0 then is no boot, data read as 0 is no log, and a read offset "written" is not. So an
// environment that can tell whether the core was reset since it last looked (ResetWitness) is asked behind the block
// (D1) and behind the data and its epoch (D2): what was read in front of a look that shows a reset is not used, and
// nothing is written for it (PassEnd::reset: every byte is still in the target's ring). Behind the writes (D3) an
// epoch that is not the session's is looked at again (settle()): the session's after all, and the offsets are written
// again; else a boot. And the offset a ring's descriptor shows at the next D1 is compared with the one written last: one
// that still stands where it stood before was swallowed, and is written again - in the next session too, where this one
// was ended on the same boot (goOnFrom()).
//
// The look shows a reset once: whoever looked took it, and the reset may go on behind that look without showing again.
// So no look alone says that the memory answers. Three rules do, none of which needs to know what the reset's bit does
// behind the first look, or which is first, the bit or the zeros:
//   - the block's id is read in front of everything else, in the same list: it is not zeros (Block::answers());
//   - behind a look that shows a reset nothing is believed for resetQuiet: the memory can still answer right at the
//     first look and with zeros behind it. This is the one time the reader has to know of the chip;
//   - an epoch of 0 that is not the session's is a reset's zeros until it was read again resetQuiet later, nothing
//     else in between. (A boot can have it: two of the 2^32 values a power-on leaves count on to it.)
//
// The control block is SEGGER's layout as rtt.hpp writes it: a 16-byte id ("SEGGER RTT"), the number of up buffers,
// the number of down buffers, then one 24-byte descriptor a buffer, up buffers first: name pointer, buffer, size, write
// offset, read offset, flags. The host owns an up buffer's read offset and a down buffer's write offset.
#include "uc_log/detail/RttEpoch.hpp"

// UC_LOG_RTT_HOT: a pass's own code, run for every look at a target's rings. In a Kvasir firmware (a debug probe) it is
// the SDK's KVASIR_HOT_FUNC, which the image's HOT_FUNCS option places (kvasir/Util/attributes.hpp: off, the default,
// changes nothing); on a host it is empty.
#if __has_include("kvasir/Util/attributes.hpp")
    #include "kvasir/Util/attributes.hpp"
    #define UC_LOG_RTT_HOT KVASIR_HOT_FUNC
#else
    #define UC_LOG_RTT_HOT
#endif

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>

namespace uc_log::host_rtt {

// ---- the control block's layout
namespace Block {
    inline constexpr std::string_view id{"SEGGER RTT"};
    inline constexpr std::uint32_t    headerSize{24};
    inline constexpr std::uint32_t    descriptorSize{24};
    inline constexpr std::uint32_t    upCountAt{16};
    inline constexpr std::uint32_t    downCountAt{20};
    // offsets inside a descriptor
    inline constexpr std::uint32_t nameField{0};
    inline constexpr std::uint32_t bufferField{4};
    inline constexpr std::uint32_t sizeField{8};
    inline constexpr std::uint32_t writeOffsetField{12};
    inline constexpr std::uint32_t readOffsetField{16};
    inline constexpr std::uint32_t flagsField{20};

    /// Bytes of a block with `buffers` descriptors.
    constexpr std::size_t bytesFor(std::size_t buffers) {
        return headerSize + (descriptorSize * buffers);
    }

    /// Where descriptor `index` starts, from the block's address.
    constexpr std::uint32_t descriptorAt(std::size_t index) {
        return headerSize + (descriptorSize * static_cast<std::uint32_t>(index));
    }

    /// Bytes waiting in a ring (offsets below `size`).
    constexpr std::uint32_t filled(std::uint32_t size,
                                   std::uint32_t writeOffset,
                                   std::uint32_t readOffset) {
        return writeOffset >= readOffset ? writeOffset - readOffset
                                         : size - readOffset + writeOffset;
    }

    /// Bytes a ring can still take: one slot stays free, so full and empty differ (offsets below `size`).
    constexpr std::uint32_t space(std::uint32_t size,
                                  std::uint32_t writeOffset,
                                  std::uint32_t readOffset) {
        return size - 1U - filled(size, writeOffset, readOffset);
    }

    /// The little-endian word at `offset` of `bytes` (every target read here is a little-endian Cortex-M).
    [[UC_LOG_RTT_HOT]] constexpr std::uint32_t word(std::span<std::byte const> bytes,
                                                    std::size_t                offset) {
        std::uint32_t value{};
        for(std::size_t i = 0; i != 4; ++i) {
            value |= std::to_integer<std::uint32_t>(bytes[offset + i]) << (8U * i);
        }
        return value;
    }

    /// The first bytes of a block that hold its id, in whole words.
    inline constexpr std::size_t idBytes{12};

    /// Whether `block`, read from the id on, came from a memory that answers: the id's first word is not 0, what a chip
    /// held in reset answers with. (A block whose id was cleared reads so too.)
    [[UC_LOG_RTT_HOT]] constexpr bool answers(std::span<std::byte const> block) {
        return word(block, 0) != 0;
    }

    [[UC_LOG_RTT_HOT]] constexpr bool hasId(std::span<std::byte const> block) {
        if(block.size() < id.size()) { return false; }
        for(std::size_t i = 0; i != id.size(); ++i) {
            if(std::to_integer<char>(block[i]) != id[i]) { return false; }
        }
        return true;
    }
}   // namespace Block

/// What reading and writing a target's rings needs of whoever does it. A memory access says whether it worked; time is
/// only ever a difference, and a wait is the short pause between two looks at a target that is starting.
template<typename E>
concept Environment = requires(E&                         e,
                               std::uint32_t              address,
                               std::span<std::byte>       out,
                               std::span<std::byte const> in,
                               std::uint32_t              value,
                               std::chrono::microseconds  time) {
    { e.read(address, out) } -> std::same_as<bool>;
    { e.write(address, in) } -> std::same_as<bool>;
    { e.writeWord(address, value) } -> std::same_as<bool>;
    { e.now() } -> std::same_as<std::chrono::microseconds>;
    { e.wait(time) } -> std::same_as<void>;
};

/// One access of a list (readInto()): bytes read from the target, or - `out` empty - a word written to it.
struct Access {
    std::uint32_t        address{};
    std::span<std::byte> out{};
    std::uint32_t        value{};

    [[nodiscard]] constexpr bool isRead() const { return !out.empty(); }
};

/// An Environment that takes a list of accesses whole: carried out in order, the count of those that were done from
/// the first on. What it leaves undone is asked for again one access at a time (read(), writeWord()), so a batch()
/// that stops at the first trouble - a target that was busy for one transfer - loses nothing but its speed.
template<typename E>
concept BatchEnvironment = Environment<E> && requires(E& e, std::span<Access const> list) {
    { e.batch(list) } -> std::same_as<std::size_t>;
};

/// An Environment that knows whether the target was reset: resetLook() is the access whose value says so (a word that
/// its read clears), to be the last of a list; resetSince() takes that value - or nothing, where the list ended in front
/// of it: the look is made by itself then - and says whether a reset was seen since the look before. Not known: true.
template<typename E>
concept ResetWitness
  = Environment<E>
 && requires(E& e, std::span<std::byte, 4> out, std::span<std::byte const> value) {
        { e.resetLook(out) } -> std::same_as<Access>;
        { e.resetSince(value) } -> std::same_as<bool>;
    };

/// Where readInto() put a ring's bytes: `bytes` of them from `at` of its buffer, in the ring's order.
struct Part {
    std::uint32_t at{};
    std::uint32_t bytes{};
    bool          operator==(Part const&) const = default;
};

/// What bounds a readInto() pass besides its buffer.
struct PassBounds {
    /// Bytes in all, at most: what the caller has room for behind the pass.
    std::size_t most{~std::size_t{}};
    /// The pass reads no further ring bytes once this much time is gone since it began (it ends with what it has:
    /// D2, the writes, D3); the first firstGroup bytes are read whatever the time. Zero: no bound.
    std::chrono::microseconds readTime{};
};

/// One ring as its descriptor described it when the session opened.
struct Ring {
    std::uint32_t descriptor{};   // the address of its 24-byte descriptor
    std::uint32_t buffer{};
    std::uint32_t size{};
    std::uint32_t namePointer{};
    std::uint32_t flags{};
};

/// A read offset that landed in a new boot's block: what the repair found there.
struct LandedReadOffset {
    std::size_t   ring{};
    std::uint32_t staleOffset{};   // the old boot's read offset the pass wrote
    std::uint32_t writeOffset{};   // the new boot's write offset at the repair
    std::uint32_t size{};
    /// From the epoch read before the write to the repair. The block was re-initialised inside it: at that read the
    /// epoch was still the session's, and a boot makes it odd before its .data copy re-initialises the block.
    std::chrono::microseconds window{};

    /// What could have been lost: nothing, unless the new boot wrapped over its own first bytes while the stale offset
    /// stood - it must have written at least a whole ring since its init, inside `window`.
    [[nodiscard]] constexpr std::uint32_t bytesForALoss() const { return size; }
};

/// How much of a ring one pass takes. halfWhenShared: with more than one ring holding data, at most half of each (and
/// at least 512 bytes) - a full big ring does not keep the reader from a small one for the whole time its bytes take;
/// one ring alone is read whole. none: every ring whole, up to its write offset, so each read ends on a record
/// boundary - the drain at a session's end.
enum class Cap : std::uint8_t { halfWhenShared, none };

/// How a pass ended.
enum class PassEnd : std::uint8_t {
    done,   // what `taken` says was read and is the caller's; a block without its id reads nothing
    reinit,   // a boot since the session began: nothing is handed out, the session is over (reinitSeen())
    offsetsOutOfRange,   // ring `ring`'s offsets are outside it: nothing was read, the session is over
    failed,   // a memory access failed and nothing is handed out (`unsaved` bytes had their read offset moved)
    failedAfterData,   // a memory access failed after rings were read: `taken` is the caller's, then the failure
    reset   // (ResetWitness) the core was in reset while the pass read, or a moment ago, or the memory answers with
    // zeros where the block's id stood (state().there: false then): nothing of it is believed, handed out or
    // written, every byte is still in the target's ring and the session goes on
};

struct Pass {
    PassEnd end{};
    /// offsetsOutOfRange: which up ring.
    std::size_t ring{};
    /// failed: bytes the target was told were read (their read offset written) that this pass does not hand out - the
    /// access that failed was the epoch check behind such a write.
    std::uint32_t unsaved{};
    /// done, by readInto(): the pass stopped reading at its time bound (PassBounds::readTime) and left ring bytes it
    /// had planned to take - or, going on for one ring (chase()), stopped at that bound or at its buffer's end while
    /// the ring still gave bytes.
    bool byTime{};
};

/// What the last pass saw of the block.
struct BlockState {
    bool          there{};   // its id is at its address
    std::uint32_t upRings{};
    std::uint32_t downRings{};
};

/// A session on one control block: opened once, then passes. `MaxRings`: the most up rings, and the most down rings,
/// a block may have (the storage is in here).
template<std::size_t MaxRings>
class Rings {
public:
    static constexpr std::chrono::milliseconds epochSettle{200};
    static constexpr std::chrono::milliseconds epochPoll{1};
    /// How long behind a look that showed a reset the memory is not believed (the top of this file): longer than a
    /// reset's zeros take to begin. Their end needs no time of its own, the block's id says it. (An RP2350 in a watchdog
    /// reset has its memory back within 1 ms of the first look that showed it.)
    static constexpr std::chrono::milliseconds resetQuiet{3};

    /// The control block at `address` (the map file's) with `totalBuffers` descriptors, read once; nullopt if no
    /// "SEGGER RTT" block with exactly these buffers and sane descriptors is there, or it cannot be read. With
    /// `epochAddress` the session is fenced by the RTT epoch: open() waits up to epochSettle for a boot that is
    /// re-initialising the block (an odd epoch), and one that stays odd - a boot that died in its init - has every up
    /// ring's unread bytes skipped unread (staleSkipped()): from the middle of a record they would decode as damage.
    template<Environment E>
    [[nodiscard]] static constexpr std::optional<Rings>
    open(E&                           environment,
         std::uint32_t                address,
         std::uint32_t                totalBuffers,
         std::optional<std::uint32_t> epochAddress = std::nullopt) {
        if(address == 0 || totalBuffers == 0 || totalBuffers > 2 * MaxRings) {
            return std::nullopt;
        }
        std::array<std::byte, Block::bytesFor(2 * MaxRings)> storage{};
        auto const raw      = std::span{storage}.first(Block::bytesFor(totalBuffers));
        auto const deadline = environment.now() + epochSettle;
        // The block and the epoch belong together: read again where the epoch had to settle in between (the block was
        // the boot's before, or half written). And neither is a reset's zeros (the top of this file): read again until
        // they were read resetQuiet behind the last look that showed one, the id there, and an epoch of 0 twice that
        // far apart. Zeros with no reset seen may be one's whose look somebody else took: asked again for resetQuiet.
        auto const                               began = environment.now();
        std::optional<std::chrono::microseconds> resetAt{};
        std::optional<std::chrono::microseconds> zeroSince{};
        std::optional<std::uint32_t>             epoch{};
        while(true) {
            if(!environment.read(address, raw)) { return std::nullopt; }
            bool waited{};
            epoch = epochAddress ? settledEpoch(environment, *epochAddress, deadline, waited)
                                 : std::nullopt;
            bool const again = waited && epoch && uc_log::Detail::epochBlockIsReady(*epoch);
            if constexpr(ResetWitness<E>) {
                bool const reset = environment.resetSince(std::span<std::byte const>{});
                auto const now   = environment.now();
                bool const zeros = !Block::answers(raw);
                if(reset) { resetAt = now; }
                if(reset || zeros || epoch != 0U) {
                    zeroSince.reset();
                } else if(!zeroSince) {
                    zeroSince = now;
                }
                if(zeros && !resetAt && now - began >= resetQuiet) { return std::nullopt; }
                if(zeros || (resetAt && now - *resetAt < resetQuiet)
                   || (zeroSince && now - *zeroSince < resetQuiet))
                {
                    if(now >= deadline) { return std::nullopt; }
                    environment.wait(epochPoll);
                    continue;
                }
            }
            // (it waits only in front of the deadline: this ends)
            if(!again) { break; }
        }
        auto const numUp   = Block::word(raw, Block::upCountAt);
        auto const numDown = Block::word(raw, Block::downCountAt);
        if(!Block::hasId(raw) || numUp > MaxRings || numDown > MaxRings
           || numUp + numDown != totalBuffers)
        {
            return std::nullopt;
        }
        Rings rings{address};
        rings.state_ = BlockState{.there = true, .upRings = numUp, .downRings = numDown};
        // an epoch that cannot be read: the session goes on without the fence
        if(epoch) {
            rings.epochAddress_ = epochAddress;
            rings.sessionEpoch_ = *epoch;
        }
        for(std::uint32_t b = 0; b != totalBuffers; ++b) {
            auto const at   = Block::descriptorAt(b);
            auto const size = Block::word(raw, at + Block::sizeField);
            if(size == 0 || Block::word(raw, at + Block::writeOffsetField) >= size
               || Block::word(raw, at + Block::readOffsetField) >= size)
            {
                return std::nullopt;
            }
            Ring const ring{.descriptor  = address + at,
                            .buffer      = Block::word(raw, at + Block::bufferField),
                            .size        = size,
                            .namePointer = Block::word(raw, at + Block::nameField),
                            .flags       = Block::word(raw, at + Block::flagsField)};
            if(b < numUp) {
                auto const rd = Block::word(raw, at + Block::readOffsetField);
                if(rd != 0 && rd != Block::word(raw, at + Block::writeOffsetField)) {
                    rings.openedUnread_ = false;
                }
                rings.up_[rings.upCount_++] = ring;
            } else {
                rings.down_[rings.downCount_++] = ring;
            }
        }
        if(rings.epochAddress_ && !uc_log::Detail::epochBlockIsReady(rings.sessionEpoch_)) {
            auto const skipped = rings.skipUnread(environment);
            if(!skipped) { return std::nullopt; }
            rings.staleSkipped_ = skipped;
        }
        return rings;
    }

    /// One pass over the up rings: the header and all up descriptors in one read, then for each ring with data its
    /// bytes into outs[i] (an empty out: ring i is not read), the epoch, its read offset, the epoch again.
    /// taken[i]: the bytes of ring i now in outs[i]. `taken` has an entry for every out.
    template<Environment E>
    [[nodiscard]] constexpr Pass readAll(E&                                    environment,
                                         std::span<std::span<std::byte> const> outs,
                                         std::span<std::uint32_t>              taken,
                                         Cap cap = Cap::halfWhenShared) {
        assert(taken.size() >= outs.size());
        std::ranges::fill(taken, 0U);
        std::array<std::byte, Block::bytesFor(MaxRings)> storage{};
        auto const raw = std::span{storage}.first(Block::bytesFor(upCount_));
        if(!environment.read(address_, raw)) { return Pass{.end = PassEnd::failed}; }
        bool const there = Block::hasId(raw);
        state_ = BlockState{.there     = there,
                            .upRings   = there ? Block::word(raw, Block::upCountAt) : 0U,
                            .downRings = there ? Block::word(raw, Block::downCountAt) : 0U};
        if(!there) { return Pass{.end = PassEnd::done}; }

        std::size_t const                   rings = std::min(upCount_, outs.size());
        std::array<std::uint32_t, MaxRings> avails{};
        std::array<std::uint32_t, MaxRings> readOffsets{};
        std::size_t                         withData{};
        for(std::size_t i = 0; i != rings; ++i) {
            auto const at = Block::descriptorAt(i);
            auto const wr = Block::word(raw, at + Block::writeOffsetField);
            auto const rd = Block::word(raw, at + Block::readOffsetField);
            if(wr >= up_[i].size || rd >= up_[i].size) {
                return Pass{.end = PassEnd::offsetsOutOfRange, .ring = i};
            }
            avails[i]      = Block::filled(up_[i].size, wr, rd);
            readOffsets[i] = rd;
            if(avails[i] != 0 && !outs[i].empty()) { ++withData; }
        }

        believed_ = true;
        left_
          = avails;   // (what a pass that ends early leaves is not known to be read up to anything)
        std::array<std::size_t, MaxRings> written{};
        std::size_t                       writtenCount{};
        std::uint32_t moved{};   // bytes whose read offset this pass has written
        for(std::size_t i = 0; i != rings; ++i) {
            auto const&         ring = up_[i];
            std::uint32_t const rd   = readOffsets[i];
            std::uint32_t const most = cap == Cap::halfWhenShared && withData > 1
                                       ? std::max<std::uint32_t>(ring.size / 2U, 512U)
                                       : ring.size;
            std::uint32_t const n    = std::min(
              {avails[i],
               most,
               static_cast<std::uint32_t>(std::min<std::size_t>(outs[i].size(), ring.size))});
            if(n == 0) { continue; }
            std::uint32_t const       first = std::min(n, ring.size - rd);
            std::uint32_t const       next  = (rd + n) % ring.size;
            std::chrono::microseconds before{};
            bool                      ok
              = environment.read(ring.buffer + rd, outs[i].first(first))
             && (first == n || environment.read(ring.buffer, outs[i].subspan(first, n - first)));
            if(ok && epochAddress_) {
                before           = environment.now();
                auto const epoch = readEpoch(environment, *epochAddress_);
                if(!epoch) {
                    ok = false;
                } else if(*epoch != sessionEpoch_) {
                    // Booted while the bytes were read: they are dropped with the pass, the offset is not written.
                    // The offsets written before went into the old block (the epoch after each was the session's):
                    // the boot's init reset them.
                    reinitSeen_ = true;
                    std::ranges::fill(taken, 0U);
                    return Pass{.end = PassEnd::reinit};
                }
            }
            ok = ok && environment.writeWord(ring.descriptor + Block::readOffsetField, next);
            if(!ok) {
                // Nothing read yet: the failure as it is. After earlier rings were read and their read offsets moved
                // in the target, those bytes exist only with the caller now: they are handed out, and the failure
                // behind them (after a look for a boot, where the target still answers).
                if(writtenCount == 0) { return Pass{.end = PassEnd::failed}; }
                static_cast<void>(dropIfReinit(environment,
                                               std::span{written}.first(writtenCount),
                                               taken,
                                               std::nullopt));
                return Pass{.end = PassEnd::failedAfterData};
            }
            written[writtenCount++] = i;
            transferred_ += n;
            moved += n;
            taken[i] = n;
            left_[i] = avails[i] - n;
            switch(dropIfReinit(environment,
                                std::span{written}.first(writtenCount),
                                taken,
                                LastWrite{.ring = i, .offset = next, .before = before}))
            {
            case Drop::no:      break;
            case Drop::dropped: return Pass{.end = PassEnd::reinit};
            case Drop::failed:
                // The check behind the write could not be made (or, a boot seen, its repair): whether a boot fell
                // into this pass is not known, and nothing of it is handed out. Without a boot seen the bytes are
                // gone from the target and from here: said, so the caller can say it.
                std::ranges::fill(taken, 0U);
                return Pass{.end = PassEnd::failed, .ring = 0, .unsaved = reinitSeen_ ? 0U : moved};
            }
        }
        return Pass{.end = PassEnd::done};
    }

    /// The first bytes of a readInto() pass that are read whatever its time bound says, and the least a later step of
    /// its reading takes: one span of a memory access port's address increment.
    static constexpr std::uint32_t firstGroup{1024};

    /// A readInto() pass goes on behind its read offset's write while one ring alone gives bytes and gives this many
    /// or more each time it is looked at: a ring that fills fast for its size. Such a ring is freed of what a look
    /// saw two lists later (the bytes and the epoch; the offset, the epoch and the next look), instead of a pass's
    /// three and whatever its caller does between two passes - between two looks it must hold what is written in
    /// that time twice, and a small ring written fast has no room for more.
    [[nodiscard]] static constexpr std::uint32_t chaseLeast(std::uint32_t ringSize) {
        return std::max<std::uint32_t>(ringSize / 8U, 64U);
    }

    /// How much of each ring a pass takes of what the rings hold (`avails`), into `out`: what `cap` allows of each
    /// (readAll's rule), and where that is more than `budget` bytes together, every ring with bytes an equal share of
    /// the budget and what a ring does not need of its share to those that hold more - the first to ask is ring
    /// `first`, so a caller that moves it on a ring a pass lets no ring wait behind the same one twice.
    [[UC_LOG_RTT_HOT]] static constexpr void allot(std::span<std::uint32_t const> avails,
                                                   std::span<Ring const>          rings,
                                                   Cap                            cap,
                                                   std::size_t                    budget,
                                                   std::size_t                    first,
                                                   std::span<std::uint32_t>       out) {
        std::size_t const count = std::min({avails.size(), rings.size(), out.size()});
        std::size_t       withData{};
        for(std::size_t i = 0; i != count; ++i) {
            if(avails[i] != 0) { ++withData; }
        }
        std::uint64_t wantedInAll{};
        for(std::size_t i = 0; i != count; ++i) {
            std::uint32_t const most = cap == Cap::halfWhenShared && withData > 1
                                       ? std::max<std::uint32_t>(rings[i].size / 2U, 512U)
                                       : rings[i].size;
            out[i]                   = std::min(avails[i], most);
            wantedInAll += out[i];
        }
        if(withData == 0 || wantedInAll <= budget) { return; }
        auto const                          share = static_cast<std::uint32_t>(budget / withData);
        std::array<std::uint32_t, MaxRings> wanted{};
        std::size_t                         left = budget;
        for(std::size_t i = 0; i != count; ++i) {
            wanted[i] = out[i];
            out[i]    = std::min(out[i], share);
            left -= out[i];
        }
        for(std::size_t k = 0; k != count && left != 0; ++k) {
            std::size_t const i = (first + k) % count;
            auto const        extra
              = static_cast<std::uint32_t>(std::min<std::size_t>(wanted[i] - out[i], left));
            out[i] += extra;
            left -= extra;
        }
    }

    /// `list` carried out in order: how many of its accesses were, from the first on. An environment with batch()
    /// gets it whole; what that leaves undone is asked for again one access at a time, as every access is of an
    /// environment without it.
    template<Environment E>
    [[UC_LOG_RTT_HOT]] static constexpr std::size_t carryOut(E&                      environment,
                                                             std::span<Access const> list) {
        std::size_t done{};
        if constexpr(BatchEnvironment<E>) { done = std::min(environment.batch(list), list.size()); }
        for(; done != list.size(); ++done) {
            auto const& access = list[done];
            if(!(access.isRead() ? environment.read(access.address, access.out)
                                 : environment.writeWord(access.address, access.value)))
            {
                break;
            }
        }
        return done;
    }

    /// What carryOutLooked() did: the caller's accesses carried out, and whether a reset was seen behind them.
    struct Looked {
        std::size_t done{};
        bool        reset{};
    };

    /// The first `count` accesses of `list` carried out, and behind them in the same list - it has room for one more -
    /// the look for a reset, where the environment has one (ResetWitness).
    template<Environment E>
    [[UC_LOG_RTT_HOT]] static constexpr Looked carryOutLooked(E&                environment,
                                                              std::span<Access> list,
                                                              std::size_t       count) {
        if constexpr(ResetWitness<E>) {
            std::array<std::byte, 4> word{};
            list[count]     = environment.resetLook(word);
            auto const done = carryOut(environment, std::span<Access const>{list}.first(count + 1));
            auto const value
              = std::span<std::byte const>{word}.first(done > count ? word.size() : 0);
            return Looked{.done = std::min(done, count), .reset = environment.resetSince(value)};
        } else {
            return Looked{.done = carryOut(environment, std::span<Access const>{list}.first(count)),
                          .reset = false};
        }
    }

    /// The bytes `left` reads at the pace of `read` bytes in `gone` (readInto's next group). In 32 bits where the
    /// product fits - a pass's bytes (a few KiB) times its time left in microseconds (a few ms) does, and a division of
    /// 64 bits is a library call on a 32-bit core, made with every group -, in 64 where it does not.
    [[nodiscard]] static constexpr std::uint32_t paced(std::uint32_t             read,
                                                       std::chrono::microseconds left,
                                                       std::chrono::microseconds gone) {
        auto const leftTicks = static_cast<std::uint64_t>(std::max<std::int64_t>(left.count(), 0));
        auto const goneTicks = static_cast<std::uint64_t>(std::max<std::int64_t>(gone.count(), 1));
        if(read <= 0xFFFFU && leftTicks <= 0xFFFFU && goneTicks <= 0xFFFF'FFFFU) {
            return (read * static_cast<std::uint32_t>(leftTicks))
                 / static_cast<std::uint32_t>(goneTicks);
        }
        return static_cast<std::uint32_t>(
          std::min<std::uint64_t>((std::uint64_t{read} * leftTicks) / goneTicks, 0xFFFF'FFFFU));
    }

    /// How long a pass asks behind its writes for an epoch it could not read (settle()); longer, and a later pass finds
    /// out. And the pause between two tries.
    static constexpr std::chrono::milliseconds resetSettle{3};
    static constexpr std::chrono::microseconds resetPoll{50};

    /// One pass over the up rings that takes what they hold (the top of this file: D1, D2, D3), as far as `buffer`
    /// and `bounds` let it (allot()): ring i's bytes are buffer[parts[i].at .. + parts[i].bytes), in the ring's order;
    /// a ring without a part is not read. Whatever the pass's end, parts says what is the caller's: every byte in it
    /// had its read offset written (or, the core in reset just then, has it written by a later pass) and exists
    /// nowhere else.
    template<Environment E>
    [[nodiscard,
      UC_LOG_RTT_HOT]] constexpr Pass
    readInto(E&                   environment,
             std::span<std::byte> buffer,
             std::span<Part>      parts,
             Cap                  cap    = Cap::halfWhenShared,
             PassBounds const&    bounds = {}) {
        std::ranges::fill(parts, Part{});
        landedCount_                                           = 0;
        auto const                                       start = environment.now();
        std::array<std::byte, Block::bytesFor(MaxRings)> storage{};
        auto const raw = std::span{storage}.first(Block::bytesFor(upCount_));
        believed_      = false;

        // D1: the offsets, and how much of each ring
        std::size_t const                   rings = std::min(upCount_, parts.size());
        std::array<std::uint32_t, MaxRings> avails{};
        std::array<std::uint32_t, MaxRings> readOffsets{};
        for(unsigned attempt = 0;; ++attempt) {
            {
                std::array<Access, 2> list{
                  Access{.address = address_, .out = raw, .value = 0}
                };
                auto const looked = carryOutLooked(environment, std::span{list}, 1);
                if(looked.done != 1) { return failedLooked(environment, looked); }
                if constexpr(ResetWitness<E>) {
                    if(looked.reset) { return unbelieved(environment); }
                    if(!Block::answers(raw)) {
                        state_ = BlockState{};
                        return unbelieved(environment);
                    }
                    if(start < quietUntil_) { return Pass{.end = PassEnd::reset}; }
                }
            }
            bool const there = Block::hasId(raw);
            state_ = BlockState{.there     = there,
                                .upRings   = there ? Block::word(raw, Block::upCountAt) : 0U,
                                .downRings = there ? Block::word(raw, Block::downCountAt) : 0U};
            if(!there) {
                believed_ = true;
                return Pass{.end = PassEnd::done};
            }
            for(std::size_t i = 0; i != rings; ++i) {
                auto const at = Block::descriptorAt(i);
                auto const wr = Block::word(raw, at + Block::writeOffsetField);
                auto const rd = Block::word(raw, at + Block::readOffsetField);
                if(wr >= up_[i].size || rd >= up_[i].size) {
                    return Pass{.end = PassEnd::offsetsOutOfRange, .ring = i};
                }
                avails[i]      = Block::filled(up_[i].size, wr, rd);
                readOffsets[i] = rd;
            }
            if constexpr(ResetWitness<E>) {
                // a read offset that stands where it stood before this session's last write of it
                if(swallowed(std::span<std::uint32_t const>{readOffsets}.first(rings))) {
                    switch(settle(environment)) {
                    case Fence::boot:
                        return repaired(environment, std::chrono::microseconds{}, parts);
                    case Fence::unknown: return Pass{.end = PassEnd::reset};
                    case Fence::session: break;
                    }
                    if(attempt != 0) { return Pass{.end = PassEnd::reset}; }
                    continue;
                }
            }
            break;
        }
        left_ = avails;
        for(std::size_t i = rings; i < upCount_; ++i) {
            auto const at = Block::descriptorAt(i);
            auto const wr = Block::word(raw, at + Block::writeOffsetField);
            auto const rd = Block::word(raw, at + Block::readOffsetField);
            left_[i]
              = wr < up_[i].size && rd < up_[i].size ? Block::filled(up_[i].size, wr, rd) : 0U;
        }
        std::array<std::uint32_t, MaxRings> takes{};
        allot(std::span<std::uint32_t const>{avails}.first(rings),
              std::span<Ring const>{up_}.first(rings),
              cap,
              std::min(buffer.size(), bounds.most),
              rings == 0 ? 0 : turn_ % rings,
              std::span{takes}.first(rings));
        ++turn_;
        // The order the rings are read in: from the ring behind the one the pass before began with, the next that
        // gives bytes. A pass its time bound ends has read from its first ring only, where that gives a group -
        // begun with the block's first ring every time, a ring behind one that is written all the time would never
        // be read (and a record of it that a pass had cut never get its rest). So every ring with bytes is the
        // first within as many passes as there are rings.
        std::array<std::size_t, MaxRings> order{};
        {
            std::size_t begin = rings == 0 ? 0 : firstRead_ % rings;
            for(std::size_t k = 0; k != rings; ++k) {
                std::size_t const i = (firstRead_ + k) % rings;
                if(takes[i] != 0) {
                    begin = i;
                    break;
                }
            }
            for(std::size_t k = 0; k != rings; ++k) { order[k] = (begin + k) % rings; }
            if(rings != 0) { firstRead_ = (begin + 1) % rings; }
        }

        // the plan: a ring's bytes behind those of the ring before it in that order, each ring in one or - round its
        // end - two stretches of the target's memory
        struct Stretch {
            std::uint32_t address{};
            std::uint32_t at{};
            std::uint32_t bytes{};
        };

        std::array<Stretch, 2 * MaxRings> stretches{};
        std::size_t                       stretchCount{};
        std::uint32_t                     planned{};
        std::size_t                       giving{};
        std::size_t                       lastGiving{};
        for(std::size_t k = 0; k != rings; ++k) {
            std::size_t const   i = order[k];
            std::uint32_t const n = takes[i];
            if(n == 0) { continue; }
            ++giving;
            lastGiving                = i;
            std::uint32_t const first = std::min(n, up_[i].size - readOffsets[i]);
            stretches[stretchCount++]
              = Stretch{.address = up_[i].buffer + readOffsets[i], .at = planned, .bytes = first};
            if(first != n) {
                stretches[stretchCount++]
                  = Stretch{.address = up_[i].buffer, .at = planned + first, .bytes = n - first};
            }
            planned += n;
        }
        if(planned == 0) {
            believed_ = true;
            return Pass{.end = PassEnd::done};
        }

        // the bytes: in steps, the time looked at between two of them; the last step brings the epoch (D2's) with it
        std::array<std::byte, 4> epochRaw{};
        bool                     whole{};   // the last step, with the epoch and the look, was made
        bool                     byTime{};
        std::uint32_t            read{};
        {
            bool const    timed = bounds.readTime != std::chrono::microseconds{};
            std::uint32_t group = timed ? std::min(planned, firstGroup) : planned;
            std::size_t   stretch{};
            std::uint32_t inStretch{};
            while(read != planned) {
                std::array<Access, (2 * MaxRings) + 2> list{};
                std::size_t                            count{};
                std::uint32_t                          inGroup{};
                while(inGroup != group) {
                    auto const&         from = stretches[stretch];
                    std::uint32_t const n    = std::min(group - inGroup, from.bytes - inStretch);
                    list[count++]            = Access{.address = from.address + inStretch,
                                                      .out     = buffer.subspan(from.at + inStretch, n),
                                                      .value   = 0};
                    inGroup += n;
                    inStretch += n;
                    if(inStretch == from.bytes) {
                        ++stretch;
                        inStretch = 0;
                    }
                }
                bool const last = read + inGroup == planned;
                if(last && epochAddress_) {
                    list[count++] = Access{.address = *epochAddress_, .out = epochRaw, .value = 0};
                }
                // the look for a reset is asked behind the last of the pass's bytes: it answers for all of them
                auto const looked
                  = last ? carryOutLooked(environment, std::span{list}, count)
                         : Looked{.done  = carryOut(environment,
                                                    std::span<Access const>{list}.first(count)),
                                  .reset = false};
                // nothing was written: every byte is still in the target's ring
                if(looked.done != count) {
                    if constexpr(ResetWitness<E>) {
                        if(!looked.reset && bootBehindFailure(environment)) {
                            return repaired(environment, std::chrono::microseconds{}, parts);
                        }
                    }
                    return failedLooked(environment, looked);
                }
                if constexpr(ResetWitness<E>) {
                    if(looked.reset) { return unbelieved(environment); }
                }
                read += inGroup;
                if(last) {
                    whole = true;
                    break;
                }
                auto const gone = environment.now() - start;
                if(gone >= bounds.readTime) {
                    byTime = true;
                    break;
                }
                // what the time left reads at the pace so far; a group at least, so that every step gets somewhere
                group = std::min(planned - read,
                                 std::max(paced(read, bounds.readTime - gone, gone), firstGroup));
            }
        }
        // what was read of each ring: the plan's bytes are in the order above
        {
            std::uint32_t rest = read;
            for(std::size_t k = 0; k != rings; ++k) {
                std::size_t const i = order[k];
                takes[i]            = std::min(takes[i], rest);
                rest -= takes[i];
            }
        }
        if(!whole) {
            std::array<Access, 2> list{};
            std::size_t           count{};
            if(epochAddress_) {
                list[count++] = Access{.address = *epochAddress_, .out = epochRaw, .value = 0};
            }
            auto const looked = carryOutLooked(environment, std::span{list}, count);
            if(looked.done != count) { return failedLooked(environment, looked); }
            if constexpr(ResetWitness<E>) {
                if(looked.reset) { return unbelieved(environment); }
            }
        }
        // D2
        if(epochAddress_ && Block::word(epochRaw, 0) != sessionEpoch_) {
            if constexpr(ResetWitness<E>) {
                if(!standsStill(environment, Block::word(epochRaw, 0))) {
                    return Pass{.end = PassEnd::reset};
                }
            }
            // Booted while the bytes were read: they are dropped with the pass, no offset is written.
            return repaired(environment, std::chrono::microseconds{}, parts);
        }
        zeroMet_ = false;   // (the session's: a 0 read before it was a reset's)

        // The read offsets, and the epoch behind them (D3's). Where one ring alone gave bytes and it fills fast for
        // its size, the next look at the rings rides behind them: the pass goes on (chase(), below).
        std::size_t const budget = std::min(buffer.size(), bounds.most);
        bool const        look   = epochAddress_ && giving == 1 && !byTime
                                && takes[lastGiving] >= chaseLeast(up_[lastGiving].size)
                                && budget - takes[lastGiving] >= chaseLeast(up_[lastGiving].size);
        std::array<std::byte, lookBytes(MaxRings)> lookStorage{};
        auto const               lookRaw = std::span{lookStorage}.first(lookBytes(upCount_));
        std::array<std::byte, 4> behindRaw{};
        std::array<Access, MaxRings + 3>    commit{};
        std::array<std::size_t, MaxRings>   written{};
        std::array<std::uint32_t, MaxRings> nexts{};
        std::size_t                         writes{};
        for(std::size_t k = 0; k != rings; ++k) {
            std::size_t const i = order[k];
            if(takes[i] == 0) { continue; }
            nexts[writes]     = (readOffsets[i] + takes[i]) % up_[i].size;
            commit[writes]    = Access{.address = up_[i].descriptor + Block::readOffsetField,
                                       .out     = {},
                                       .value   = nexts[writes]};
            written[writes++] = i;
            if constexpr(ResetWitness<E>) {
                // (an unfenced session has no epoch to tell a write that never arrived from a boot)
                moves_[i] = Move{.from = readOffsets[i],
                                 .to   = nexts[writes - 1],
                                 .made = epochAddress_.has_value(),
                                 .open = epochAddress_.has_value()};
            }
        }
        std::size_t count = writes;
        if(epochAddress_) {
            commit[count++] = Access{.address = *epochAddress_, .out = epochRaw, .value = 0};
        }
        std::size_t asked = count;
        if(look) {
            commit[asked++] = Access{.address = address_ + lookAt, .out = lookRaw, .value = 0};
            if constexpr(ResetWitness<E>) {
                commit[asked++] = Access{.address = *epochAddress_, .out = behindRaw, .value = 0};
            }
        }
        auto const        before = environment.now();
        std::size_t const carried
          = carryOut(environment, std::span<Access const>{commit}.first(asked));
        // a look that failed is a look not taken: the pass ends as one without
        std::size_t const done         = std::min(carried, count);
        std::size_t const landedWrites = std::min(done, writes);
        std::uint32_t     moved{};
        {
            std::uint32_t at{};
            for(std::size_t k = 0; k != writes; ++k) {
                auto const i = written[k];
                if(k < landedWrites) {
                    parts[i] = Part{.at = at, .bytes = takes[i]};
                    moved += takes[i];
                    left_[i] = avails[i] - takes[i];
                }
                at += takes[i];
            }
        }
        if constexpr(ResetWitness<E>) {
            if(epochAddress_ && (done != count || Block::word(epochRaw, 0) != sessionEpoch_)) {
                // The bytes are the session's (D2), whatever became of their read offsets: they are the caller's
                // unless a boot fell in between.
                if(settle(environment) == Fence::boot) {
                    return repaired(environment, before, parts);
                }
                std::uint32_t at{};
                for(std::size_t k = 0; k != writes; ++k) {
                    auto const i = written[k];
                    parts[i]     = Part{.at = at, .bytes = takes[i]};
                    left_[i]     = avails[i] - takes[i];
                    at += takes[i];
                }
                transferred_ += at;
                return Pass{.end = PassEnd::done, .ring = 0, .unsaved = 0, .byTime = byTime};
            }
            closeMoves();
        }
        transferred_ += moved;
        if(landedWrites != writes) {
            // A read offset could not be written. With none written every byte is still in the target's ring: the
            // failure as it is. Else the rings in front of it had theirs moved in the target and exist only with the
            // caller now: they are handed out, and the failure behind them (after a look for a boot, where the
            // target still answers).
            if(landedWrites == 0) { return Pass{.end = PassEnd::failed}; }
            if(epochAddress_) {
                static_cast<void>(
                  repairIfReinit(environment,
                                 std::span<std::size_t const>{written}.first(landedWrites),
                                 std::span<std::uint32_t const>{nexts}.first(landedWrites),
                                 before,
                                 parts));
                if(reinitSeen_) { return Pass{.end = PassEnd::reinit}; }
            }
            return Pass{.end = PassEnd::failedAfterData};
        }
        if(!epochAddress_) {
            return Pass{.end = PassEnd::done, .ring = 0, .unsaved = 0, .byTime = byTime};
        }
        if(done != count) {
            // The epoch behind the writes could not be read: whether a boot fell into this pass is not known, and
            // nothing of it is handed out. The bytes are gone from the target and from here: said, so the caller
            // can say it.
            std::ranges::fill(parts, Part{});
            return Pass{.end = PassEnd::failed, .ring = 0, .unsaved = moved};
        }
        // D3
        believed_ = true;
        if(Block::word(epochRaw, 0) == sessionEpoch_) {
            if(look && carried == asked) {
                return chase(environment,
                             buffer.first(budget),
                             parts[lastGiving],
                             lastGiving,
                             nexts[0],
                             bounds,
                             start,
                             lookRaw,
                             behindRaw);
            }
            return Pass{.end = PassEnd::done, .ring = 0, .unsaved = 0, .byTime = byTime};
        }
        switch(repairAfterReinit(environment,
                                 std::span<std::size_t const>{written}.first(writes),
                                 std::span<std::uint32_t const>{nexts}.first(writes),
                                 before,
                                 parts))
        {
        case Drop::failed:  return Pass{.end = PassEnd::failed};
        case Drop::no:
        case Drop::dropped: break;
        }
        return Pass{.end = PassEnd::reinit};
    }

    /// Into down ring `index`, as much as fits: the bytes taken (none while the core is in a reset); nullopt: a memory
    /// access failed.
    template<Environment E>
    [[nodiscard]] constexpr std::optional<std::size_t> write(E&                         environment,
                                                             std::size_t                index,
                                                             std::span<std::byte const> data) {
        if(index >= downCount_ || data.empty()) { return std::size_t{}; }
        auto const&              ring = down_[index];
        std::array<std::byte, 8> offsets{};
        if constexpr(ResetWitness<E>) {
            if(environment.now() < quietUntil_) { return std::size_t{}; }
            std::array<std::byte, Block::idBytes> id{};
            std::array<Access, 3>                 list{
              Access{                                 .address = address_,.out = id, .value = 0           },
              Access{.address = ring.descriptor + Block::writeOffsetField,
                     .out     = offsets,
                     .value   = 0}
            };
            auto const looked = carryOutLooked(environment, std::span{list}, 2);
            if(looked.done != 2) { return std::nullopt; }
            if(looked.reset || !Block::answers(id)) {
                static_cast<void>(unbelieved(environment));
                return std::size_t{};
            }
        } else if(!environment.read(ring.descriptor + Block::writeOffsetField, offsets)) {
            return std::nullopt;
        }
        auto const wr = Block::word(offsets, 0);   // the host's
        auto const rd = Block::word(offsets, 4);   // the target's
        if(wr >= ring.size || rd >= ring.size) { return std::size_t{}; }
        auto const n = static_cast<std::uint32_t>(
          std::min<std::size_t>(Block::space(ring.size, wr, rd), data.size()));
        if(n == 0) { return std::size_t{}; }
        std::uint32_t const first = std::min(n, ring.size - wr);
        if(!environment.write(ring.buffer + wr, data.first(first))) { return std::nullopt; }
        if(first < n && !environment.write(ring.buffer, data.subspan(first, n - first))) {
            return std::nullopt;
        }
        if(!environment.writeWord(ring.descriptor + Block::writeOffsetField, (wr + n) % ring.size))
        {
            return std::nullopt;
        }
        return std::size_t{n};
    }

    /// This session was opened in place of `before`: where that one was on the same block in the same boot (the RTT
    /// epoch says so; two sessions without one are not known to be), a read offset it wrote and the target never took is
    /// known here as it was there, and made again - its bytes were handed out. What a look showed that one of the core's
    /// reset holds for this one whatever they have in common: nothing is believed until resetQuiet behind it.
    constexpr void goOnFrom(Rings const& before) {
        quietUntil_ = before.quietUntil_;
        if(before.epochAddress_ != epochAddress_ || before.sessionEpoch_ != sessionEpoch_
           || before.address_ != address_ || before.upCount_ != upCount_ || staleSkipped_)
        {
            return;
        }
        moves_ = before.moves_;   // (without an epoch: none is noted, Move::made)
    }

    /// A look of the caller's own at the core showed a reset at `at` (ResetWitness): as one of a pass.
    constexpr void resetShown(std::chrono::microseconds at) { quietUntil_ = at + resetQuiet; }

    /// What the last readAll() saw of the block (no access of its own).
    [[nodiscard]] constexpr BlockState state() const { return state_; }

    /// Whether the last readAll() read every up ring up to the write offset it saw (a ring without an out counts as
    /// not read). A firmware moves a write offset behind a whole record (rtt.hpp writes the bytes first), so every
    /// ring stands at a record boundary then - as far as the firmware publishes records whole: a record written in
    /// pieces (LossPolicy::Silent, longer than the staging) moves it between them. Not behind a readInto() pass that
    /// did not get to a whole look at the rings (it failed, or met a reset).
    [[nodiscard]] constexpr bool caughtUp() const {
        return believed_
            && std::ranges::all_of(std::span{left_}.first(upCount_),
                                   [](std::uint32_t left) { return left == 0; });
    }

    /// Whether every up ring's read offset stood at 0 or at its write offset when the session opened: where a boot's
    /// init put it, or behind everything written - a record boundary unless a reader stopped inside a record exactly
    /// there (a read offset that wrapped to 0), which cannot be told from the ring. (A ring whose bytes open() skipped
    /// stands at its write offset: staleSkipped().)
    [[nodiscard]] constexpr bool openedUnread() const { return openedUnread_; }

    /// Bytes handed out since the session opened (modulo 2^32).
    [[nodiscard]] constexpr std::uint32_t transferred() const { return transferred_; }

    [[nodiscard]] constexpr std::span<Ring const> up() const {
        return std::span{up_}.first(upCount_);
    }

    [[nodiscard]] constexpr std::span<Ring const> down() const {
        return std::span{down_}.first(downCount_);
    }

    /// A boot happened since the session opened: the session is over.
    [[nodiscard]] constexpr bool reinitSeen() const { return reinitSeen_; }

    /// Whether the session is fenced by an epoch, and the epoch it began with.
    [[nodiscard]] constexpr bool epochKnown() const { return epochAddress_.has_value(); }

    [[nodiscard]] constexpr std::uint32_t sessionEpoch() const { return sessionEpoch_; }

    /// The epoch stayed odd at open: the bytes skipped unread then; nullopt: it settled.
    [[nodiscard]] constexpr std::optional<std::uint32_t> staleSkipped() const {
        return staleSkipped_;
    }

    /// The pass that saw the boot found its last read offset in the new block, and put it back to 0; nullopt: none.
    /// (Of a readInto() pass: the first of landedAll().)
    [[nodiscard]] constexpr std::optional<LandedReadOffset> landed() const { return landed_; }

    /// Every read offset the readInto() pass that saw the boot found in the new block (and put back to 0).
    [[nodiscard]] constexpr std::span<LandedReadOffset const> landedAll() const {
        return std::span{landedAll_}.first(landedCount_);
    }

    /// By up ring: the bytes the last pass left behind the write offset it saw (caughtUp(): none anywhere).
    [[nodiscard]] constexpr std::span<std::uint32_t const> left() const {
        return std::span{left_}.first(upCount_);
    }

private:
    // the offset write the epoch check follows: its ring, the offset written, when the epoch was read before it
    struct LastWrite {
        std::size_t               ring{};
        std::uint32_t             offset{};
        std::chrono::microseconds before{};
    };

    enum class Drop : std::uint8_t { no, dropped, failed };

    explicit constexpr Rings(std::uint32_t address) : address_{address} {}

    template<Environment E>
    static constexpr std::optional<std::uint32_t> readEpoch(E&            environment,
                                                            std::uint32_t address) {
        std::array<std::byte, 4> raw{};
        if(!environment.read(address, raw)) { return std::nullopt; }
        return Block::word(raw, 0);
    }

    // The epoch once no boot is re-initialising the block (even): a boot's .data copy takes microseconds to
    // milliseconds. Still odd after epochSettle: a boot that died in its init - what the block holds is not known to
    // be this boot's (skipUnread). nullopt: it cannot be read. `waited`: it was odd at first.
    template<Environment E>
    static constexpr std::optional<std::uint32_t> settledEpoch(E&            environment,
                                                               std::uint32_t address,
                                                               std::chrono::microseconds deadline,
                                                               bool&                     waited) {
        auto epoch = readEpoch(environment, address);
        while(epoch && !uc_log::Detail::epochBlockIsReady(*epoch) && environment.now() < deadline) {
            waited = true;
            environment.wait(epochPoll);
            epoch = readEpoch(environment, address);
        }
        return epoch;
    }

    // Every up ring's unread bytes skipped (read offset := write offset), never read. Their count; nullopt: a memory
    // access failed, or the core was in a reset: nothing is written then.
    template<Environment E>
    constexpr std::optional<std::uint32_t> skipUnread(E& environment) {
        std::array<std::byte, Block::bytesFor(MaxRings)> storage{};
        auto const            raw = std::span{storage}.first(Block::bytesFor(upCount_));
        std::array<Access, 2> list{
          Access{.address = address_, .out = raw, .value = 0}
        };
        auto const looked = carryOutLooked(environment, std::span{list}, 1);
        if(looked.done != 1 || looked.reset || !Block::hasId(raw)) { return std::nullopt; }
        std::uint32_t skipped{};
        for(std::size_t i = 0; i != upCount_; ++i) {
            auto const at = Block::descriptorAt(i);
            auto const wr = Block::word(raw, at + Block::writeOffsetField);
            auto const rd = Block::word(raw, at + Block::readOffsetField);
            if(wr >= up_[i].size || rd >= up_[i].size) { continue; }
            skipped += Block::filled(up_[i].size, wr, rd);
            if(!environment.writeWord(up_[i].descriptor + Block::readOffsetField, wr)) {
                return std::nullopt;
            }
            // (as a pass's: the first pass finds one a reset swallowed, or a new boot's block took)
            if(wr != rd) { moves_[i] = Move{.from = rd, .to = wr, .made = true, .open = true}; }
        }
        return skipped;
    }

    // The epoch check after an offset write: a boot since the session began drops the pass's bytes and puts its read
    // offsets to 0. Only the last write can have landed in the new block (the epoch read after each earlier one was
    // the session's): its ring's read offset still the written one says it did - landed_.
    template<Environment E>
    constexpr Drop dropIfReinit(E&                           environment,
                                std::span<std::size_t const> written,
                                std::span<std::uint32_t>     taken,
                                std::optional<LastWrite>     last) {
        if(!epochAddress_ || written.empty()) { return Drop::no; }
        auto const epoch = readEpoch(environment, *epochAddress_);
        if(!epoch) { return Drop::failed; }
        if(*epoch == sessionEpoch_) { return Drop::no; }
        reinitSeen_ = true;
        if(last && last->offset != 0) {
            auto const&              ring = up_[last->ring];
            std::array<std::byte, 8> offsets{};
            if(!environment.read(ring.descriptor + Block::writeOffsetField, offsets)) {
                return Drop::failed;
            }
            auto const after = environment.now();
            if(Block::word(offsets, 4) == last->offset) {
                landed_ = LandedReadOffset{.ring        = last->ring,
                                           .staleOffset = last->offset,
                                           .writeOffset = Block::word(offsets, 0),
                                           .size        = ring.size,
                                           .window      = after - last->before};
            }
        }
        for(auto const i : written) { taken[i] = 0; }
        for(auto const i : written) {
            if(!environment.writeWord(up_[i].descriptor + Block::readOffsetField, 0)) {
                return Drop::failed;
            }
        }
        return Drop::dropped;
    }

    // The look that rides behind a pass's writes: every up ring's write and read offset, from the first ring's write
    // offset to the last one's read offset.
    static constexpr std::uint32_t lookAt{
      static_cast<std::uint32_t>(Block::descriptorAt(0) + Block::writeOffsetField)};

    [[nodiscard]] static constexpr std::size_t lookBytes(std::size_t rings) {
        return rings == 0 ? 0
                          : Block::descriptorAt(rings - 1) + Block::readOffsetField + 4U - lookAt;
    }

    // readInto()'s pass going on for up ring `ring`, whose bytes of the pass so far are `part` of `buffer` and whose
    // read offset is written behind them (`expected`): `look` is what the rings' offsets were behind that write. Each round takes
    // what the ring got (one group at most), behind the ring's bytes so far, with the pass's own decisions: the epoch
    // behind the bytes (D2), the read offset, the epoch behind it (D3) - and the next look in that list. It ends
    // where the ring gave less than chaseLeast(), another ring has bytes, the buffer or the time is used up - or as
    // a pass ends; the rounds before are the caller's whatever the end (their read offsets are written, D3 passed).
    template<Environment E>
    [[UC_LOG_RTT_HOT]] constexpr Pass chase(E&                        environment,
                                            std::span<std::byte>      buffer,
                                            Part&                     part,
                                            std::size_t               ring,
                                            std::uint32_t             expected,
                                            PassBounds const&         bounds,
                                            std::chrono::microseconds start,
                                            std::span<std::byte>      look,
                                            std::span<std::byte>      behind) {
        // the look a round begins with is a fenced session's (readInto): without the fence there is none to go on from
        if(!epochAddress_) { return Pass{.end = PassEnd::done}; }
        std::uint32_t const epochAt = *epochAddress_;
        auto const&         r       = up_[ring];
        std::uint32_t const least   = chaseLeast(r.size);
        bool const          timed   = bounds.readTime != std::chrono::microseconds{};
        while(true) {
            // The offsets read between two epochs of the session are the block's. (An epoch of 0 says nothing: the
            // look is asked.) A reset that began and was over between the two epochs has not been looked at yet: it
            // shows at the look behind this round's bytes, or its swallowed offset at the next pass's D1.
            if constexpr(ResetWitness<E>) {
                if(Block::word(behind, 0) != sessionEpoch_) {
                    believed_ = false;
                    return Pass{.end = PassEnd::done};
                }
                if(sessionEpoch_ == 0 && environment.resetSince(std::span<std::byte const>{})) {
                    static_cast<void>(unbelieved(environment));
                    return Pass{.end = PassEnd::done};
                }
            }
            // D1 for the look
            bool          others{};
            std::uint32_t avail{};
            std::uint32_t rd{};
            for(std::size_t i = 0; i != upCount_; ++i) {
                auto const at = Block::descriptorAt(i) - lookAt;
                auto const w  = Block::word(look, at + Block::writeOffsetField);
                auto const o  = Block::word(look, at + Block::readOffsetField);
                if(w >= up_[i].size || o >= up_[i].size) {
                    return Pass{.end = PassEnd::offsetsOutOfRange, .ring = i};
                }
                left_[i] = Block::filled(up_[i].size, w, o);
                if(i == ring) {
                    avail = left_[i];
                    rd    = o;
                } else if(left_[i] != 0) {
                    others = true;
                }
            }
            std::uint32_t const used = part.at + part.bytes;
            auto const          room
              = static_cast<std::uint32_t>(std::min<std::size_t>(buffer.size() - used, firstGroup));
            std::uint32_t const take = std::min(avail, room);
            // the read offset is the one this pass wrote, or the block is not as the pass left it
            if(others || rd != expected || avail < least) { return Pass{.end = PassEnd::done}; }
            // the ring still gives, the pass cannot take it: told, so that the caller comes back at once
            if(take < least || (timed && environment.now() - start >= bounds.readTime)) {
                return Pass{.end = PassEnd::done, .ring = 0, .unsaved = 0, .byTime = true};
            }
            // the bytes and the epoch behind them (D2's)
            std::array<std::byte, 4> epochRaw{};
            {
                std::uint32_t const   first = std::min(take, r.size - rd);
                std::array<Access, 4> list{};
                std::size_t           count{};
                list[count++] = Access{.address = r.buffer + rd,
                                       .out     = buffer.subspan(used, first),
                                       .value   = 0};
                if(first != take) {
                    list[count++] = Access{.address = r.buffer,
                                           .out     = buffer.subspan(used + first, take - first),
                                           .value   = 0};
                }
                list[count++]     = Access{.address = epochAt, .out = epochRaw, .value = 0};
                auto const looked = carryOutLooked(environment, std::span{list}, count);
                // nothing of this round was written: its bytes are still in the target's ring
                if(looked.done != count) { return failedLooked(environment, looked); }
                if constexpr(ResetWitness<E>) {
                    if(looked.reset
                       || (Block::word(epochRaw, 0) != sessionEpoch_
                           && !standsStill(environment, Block::word(epochRaw, 0))))
                    {
                        static_cast<void>(unbelieved(environment));
                        return Pass{.end = PassEnd::done};
                    }
                }
            }
            if(Block::word(epochRaw, 0) != sessionEpoch_) {
                reinitSeen_ = true;
                return Pass{.end = PassEnd::reinit};
            }
            // the read offset, the epoch behind it (D3's), the next look
            std::uint32_t const         next = (rd + take) % r.size;
            std::array<Access, 4> const commit{
              Access{.address = r.descriptor + Block::readOffsetField,       .out = {}, .value = next},
              Access{                              .address = epochAt, .out = epochRaw,    .value = 0},
              Access{                    .address = address_ + lookAt,     .out = look,    .value = 0},
              Access{                              .address = epochAt,   .out = behind,    .value = 0}
            };
            static constexpr std::size_t asked  = ResetWitness<E> ? 4 : 3;
            auto const                   before = environment.now();
            if constexpr(ResetWitness<E>) {
                moves_[ring] = Move{.from = rd, .to = next, .made = true, .open = true};
            }
            std::size_t const done
              = carryOut(environment, std::span<Access const>{commit}.first(asked));
            if constexpr(ResetWitness<E>) {
                if(done < 2 || Block::word(epochRaw, 0) != sessionEpoch_) {
                    // as behind a pass's writes (readInto): the round's bytes are the session's
                    if(settle(environment) == Fence::boot) {
                        std::array<Part, 1> dropped{};
                        return repaired(environment, before, dropped);
                    }
                    transferred_ += take;
                    part.bytes += take;
                    believed_ = false;
                    return Pass{.end = PassEnd::done};
                }
                closeMoves();
            }
            if(done == 0) { return Pass{.end = PassEnd::failed}; }
            transferred_ += take;
            if(done == 1) {
                // The epoch behind the write could not be read: whether a boot fell into this round is not known,
                // its bytes are not handed out and are gone from the target - said.
                return Pass{.end = PassEnd::failed, .ring = 0, .unsaved = take};
            }
            if(Block::word(epochRaw, 0) != sessionEpoch_) {
                std::array<Part, 1>                dropped{};
                std::array<std::size_t, 1> const   written{ring};
                std::array<std::uint32_t, 1> const nexts{next};
                if(repairAfterReinit(environment, written, nexts, before, dropped) == Drop::failed)
                {
                    return Pass{.end = PassEnd::failed};
                }
                return Pass{.end = PassEnd::reinit};
            }
            part.bytes += take;
            left_[ring] = avail - take;
            expected    = next;
            if(done != asked) { return Pass{.end = PassEnd::done}; }
        }
    }

    // One read offset as readInto() wrote it last in this session: where it stood, where it was put (never the same: a
    // pass takes less than a ring), and whether the epoch behind that write is still to be seen (`open`).
    struct Move {
        std::uint32_t from{};
        std::uint32_t to{};
        bool          made{};
        bool          open{};
    };

    // Whether a ring's read offset, as a block read with no reset around it shows it (`now`), stands where it stood
    // before the last write of it: that write never reached the memory. Any other offset is the target's word.
    constexpr bool swallowed(std::span<std::uint32_t const> now) {
        bool any{};
        for(std::size_t i = 0; i != now.size(); ++i) {
            if(!moves_[i].made || now[i] == moves_[i].to) { continue; }
            if(now[i] == moves_[i].from) {
                moves_[i].open = true;
                any            = true;
            } else {
                moves_[i].made = moves_[i].open;   // (one not settled yet may still meet its boot)
            }
        }
        return any;
    }

    constexpr void closeMoves() {
        for(auto& move : moves_) { move.open = false; }
    }

    // What a look that showed a reset, or zeros, leave of a pass: nothing is believed, nor for resetQuiet behind it.
    template<ResetWitness E>
    constexpr Pass unbelieved(E& environment) {
        quietUntil_ = environment.now() + resetQuiet;
        zeroMet_    = false;
        believed_   = false;
        return Pass{.end = PassEnd::reset};
    }

    // A list that was not carried out whole: a failure - and a reset its look showed is not forgotten with it.
    template<Environment E>
    constexpr Pass failedLooked(E&            environment,
                                Looked const& looked) {
        if constexpr(ResetWitness<E>) {
            if(looked.reset) { static_cast<void>(unbelieved(environment)); }
        }
        return Pass{.end = PassEnd::failed};
    }

    // Reading a ring's bytes failed: whether that ring is an earlier boot's. A session that began on the block of a crashed
    // firmware can have a buffer that is no memory; the boot that puts it right is met by no pass, as each one fails in
    // front of its epoch. One look at the epoch, then; an access that fails as well says nothing.
    template<ResetWitness E>
    [[gnu::noinline]] constexpr bool bootBehindFailure(E& environment) {
        if(!epochAddress_) { return false; }
        std::array<std::byte, 4> epochRaw{};
        std::array<Access, 2>    list{
          Access{.address = *epochAddress_, .out = epochRaw, .value = 0}
        };
        auto const looked = carryOutLooked(environment, std::span{list}, 1);
        if(looked.done != 1) { return false; }
        if(looked.reset) {
            static_cast<void>(unbelieved(environment));
            return false;
        }
        auto const epoch = Block::word(epochRaw, 0);
        return epoch != sessionEpoch_ && standsStill(environment, epoch);
    }

    // Whether `epoch`, which is not the session's, is a word the target holds: any but 0 is; 0 is a reset's until the
    // next epoch read, resetQuiet later, is 0 again.
    template<ResetWitness E>
    constexpr bool standsStill(E&            environment,
                               std::uint32_t epoch) {
        if(epoch != 0 || zeroMet_) { return true; }
        static_cast<void>(unbelieved(environment));
        zeroMet_ = true;
        return false;
    }

    // What the epoch says.
    enum class Fence : std::uint8_t { session, boot, unknown };

    // The epoch behind the pass's read-offset writes was not the session's, or could not be read: the epoch looked at
    // again, the block's id in front of it, the look for a reset behind it. The session's: every open write (Move::open)
    // made again, the epoch behind it. Another: a boot. unknown: a reset's zeros, or no access went through within
    // resetSettle - the writes stay open, a later pass finds out.
    template<ResetWitness E>
    constexpr Fence settle(E& environment) {
        if(!epochAddress_) { return Fence::unknown; }
        auto const deadline = environment.now() + resetSettle;
        while(true) {
            std::array<std::byte, Block::idBytes> id{};
            std::array<std::byte, 4>              epochRaw{};
            std::array<Access, 3>                 list{
              Access{      .address = address_,       .out = id, .value = 0},
              Access{.address = *epochAddress_, .out = epochRaw, .value = 0}
            };
            auto const looked = carryOutLooked(environment, std::span{list}, 2);
            if(looked.reset || (looked.done != 0 && !Block::answers(id))) {
                static_cast<void>(unbelieved(environment));
                return Fence::unknown;
            }
            if(looked.done == 2) {
                auto const epoch = Block::word(epochRaw, 0);
                if(epoch != sessionEpoch_) {
                    return standsStill(environment, epoch) ? Fence::boot : Fence::unknown;
                }
                std::array<Access, MaxRings + 1> writes{};
                std::size_t                      count{};
                for(std::size_t i = 0; i != upCount_; ++i) {
                    if(!moves_[i].open) { continue; }
                    writes[count++] = Access{.address = up_[i].descriptor + Block::readOffsetField,
                                             .out     = {},
                                             .value   = moves_[i].to};
                }
                writes[count++] = Access{.address = *epochAddress_, .out = epochRaw, .value = 0};
                if(carryOut(environment, std::span<Access const>{writes}.first(count)) == count
                   && Block::word(epochRaw, 0) == sessionEpoch_)
                {
                    closeMoves();
                    zeroMet_ = false;
                    return Fence::session;
                }
            }
            if(environment.now() >= deadline) { return Fence::unknown; }
            environment.wait(resetPoll);
        }
    }

    // A boot: the pass's end. Every read offset written whose epoch was not seen behind it (Move::open) may have
    // landed in the new block: repairAfterReinit(). `before`: when the epoch was read in front of the last writes; zero:
    // an earlier pass's.
    template<Environment E>
    constexpr Pass repaired(E&                        environment,
                            std::chrono::microseconds before,
                            std::span<Part>           parts) {
        reinitSeen_ = true;
        std::ranges::fill(parts, Part{});
        std::array<std::size_t, MaxRings>   written{};
        std::array<std::uint32_t, MaxRings> nexts{};
        std::size_t                         count{};
        for(std::size_t i = 0; i != upCount_; ++i) {
            if(!moves_[i].open) { continue; }
            written[count] = i;
            nexts[count++] = moves_[i].to;
        }
        if(count != 0
           && repairAfterReinit(environment,
                                std::span<std::size_t const>{written}.first(count),
                                std::span<std::uint32_t const>{nexts}.first(count),
                                before,
                                parts)
                == Drop::failed)
        {
            return Pass{.end = PassEnd::failed};
        }
        closeMoves();
        return Pass{.end = PassEnd::reinit};
    }

    // A readInto() pass whose epoch behind the writes (or, a write having failed, the epoch looked at then) is
    // not the session's: a boot. Each ring written (`written`, with the offsets in `nexts`) has its offsets read back:
    // one still at the offset written took it in the new boot's block - landedAll(). The pass's bytes are dropped
    // and every read offset written is put to 0, where the boot's init put it.
    template<Environment E>
    constexpr Drop repairAfterReinit(E&                             environment,
                                     std::span<std::size_t const>   written,
                                     std::span<std::uint32_t const> nexts,
                                     std::chrono::microseconds      before,
                                     std::span<Part>                parts) {
        reinitSeen_ = true;
        std::ranges::fill(parts, Part{});
        std::array<std::array<std::byte, 8>, MaxRings> offsets{};
        std::array<Access, MaxRings + 1>               list{};
        std::array<std::size_t, MaxRings>              asked{};
        std::size_t                                    count{};
        for(std::size_t k = 0; k != written.size(); ++k) {
            if(nexts[k] == 0) {
                continue;
            }   // where the boot's init puts it: nothing to tell apart
            list[count]    = Access{.address = up_[written[k]].descriptor + Block::writeOffsetField,
                                    .out     = offsets[count],
                                    .value   = 0};
            asked[count++] = k;
        }
        if(carryOut(environment, std::span<Access const>{list}.first(count)) != count) {
            return Drop::failed;
        }
        auto const after = environment.now();
        if(before == std::chrono::microseconds{}) { before = after; }
        landedCount_ = 0;
        for(std::size_t a = 0; a != count; ++a) {
            auto const k = asked[a];
            if(Block::word(offsets[a], 4) != nexts[k]) { continue; }
            LandedReadOffset const landed{.ring        = written[k],
                                          .staleOffset = nexts[k],
                                          .writeOffset = Block::word(offsets[a], 0),
                                          .size        = up_[written[k]].size,
                                          .window      = after - before};
            if(landedCount_ == 0) { landed_ = landed; }
            landedAll_[landedCount_++] = landed;
        }
        for(std::size_t k = 0; k != written.size(); ++k) {
            list[k] = Access{.address = up_[written[k]].descriptor + Block::readOffsetField,
                             .out     = {},
                             .value   = 0};
        }
        // (a reset around the repair: neither what was read nor what was written is known to be the block's)
        auto const looked = carryOutLooked(environment, std::span{list}, written.size());
        return looked.done != written.size() || looked.reset ? Drop::failed : Drop::dropped;
    }

    // The look for a boot behind read offsets of which a later one could not be written: the epoch, and a boot's
    // repair (repairAfterReinit). Drop::no: no boot - the rings written stay the caller's.
    template<Environment E>
    constexpr Drop repairIfReinit(E&                             environment,
                                  std::span<std::size_t const>   written,
                                  std::span<std::uint32_t const> nexts,
                                  std::chrono::microseconds      before,
                                  std::span<Part>                parts) {
        if(!epochAddress_) { return Drop::no; }
        auto const epoch = readEpoch(environment, *epochAddress_);
        if(!epoch) { return Drop::failed; }
        if(*epoch == sessionEpoch_) { return Drop::no; }
        return repairAfterReinit(environment, written, nexts, before, parts);
    }

    std::uint32_t              address_;
    std::array<Ring, MaxRings> up_{};
    std::array<Ring, MaxRings> down_{};
    std::size_t                upCount_{};
    std::size_t                downCount_{};
    std::uint32_t              transferred_{};
    // by up ring: the bytes the last pass left behind the write offset it saw
    std::array<std::uint32_t, MaxRings> left_{};
    bool                                believed_{true};   // left_ is what the target's block said
    std::array<Move, MaxRings>
                              moves_{};   // by up ring: its read offset's last write (ResetWitness)
    std::chrono::microseconds quietUntil_{};   // nothing is believed before (unbelieved())
    bool zeroMet_{};   // the last epoch read was a 0 that is not the session's (standsStill())
    bool openedUnread_{true};   // openedUnread()
    std::optional<std::uint32_t>    epochAddress_{};
    std::uint32_t                   sessionEpoch_{};
    std::optional<LandedReadOffset> landed_{};
    std::array<LandedReadOffset, MaxRings>
                landedAll_{};   // of the readInto() pass that saw the boot
    std::size_t landedCount_{};
    std::size_t
      turn_{};   // readInto() passes: which ring asks first for what the others leave of the budget
    std::size_t firstRead_{};   // the ring behind the one the last readInto() pass read first
    std::optional<std::uint32_t> staleSkipped_{};
    bool                         reinitSeen_{};
    BlockState                   state_{};
};

}   // namespace uc_log::host_rtt
