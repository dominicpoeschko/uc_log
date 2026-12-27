#pragma once
// What a Kvasir debug probe and its clients say to each other: the messages, how they are framed, and the hash both
// ends compare before the first of them. One header for both ends - the probe's firmware and the printer include this
// file - with nothing in it but aglio, mp-units and the standard library.
//
// A client has two channels to a probe, each a stream of bytes that arrive whole and in order (two TCP connections, two
// pairs of USB bulk endpoints):
//   - control: the client asks (Request), the probe answers (Answer), one answer a request, in the order asked;
//   - stream: the client says whose it is (StreamOpen), then the probe tells (Block) what happens without being asked -
//     the target was reset, another client attached -, for a client that opened RTT the bytes of the rings, and for
//     the one that started a profile what it sampled. A
//     client that asked for every byte says there which of them it has (StreamAck): the probe keeps the rest for it,
//     also across connections.
// Both begin with a Preamble from each side: 16 bytes that are the same whatever the messages are. Only when both
// preambles carry the same schema hash does a message follow. Each message then is one Frame. What a Preamble and a
// Frame are lies outside this file's text (aglio/preamble.hpp, Framing.hpp), and so does how a request and its answer
// go together (Rpc.hpp); what is here of them - the magic, the longest body, the request and answer types - is hashed.
//
// The containers are a parameter (Wire<C>): the probe fills static ones, a client std::vector and std::string. The
// bytes are the same. A client keeps to the capacities in Limit: a range longer than the probe's container does not
// parse there, and what does not parse ends the connection.

#ifndef AGLIO_USE_MP_UNITS
    #error "uc_log/probe/Wire.hpp sends mp-units quantities: build with AGLIO_USE_MP_UNITS"
#endif

#include "uc_log/probe/Framing.hpp"
#include "uc_log/probe/Rpc.hpp"

#include <aglio/preamble.hpp>
#include <aglio/serializer.hpp>
#include <aglio/shape.hpp>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <mp-units/systems/si.h>
#include <optional>
#include <ratio>
#include <span>
#include <variant>

namespace uc_log::probe {

// ---- the schema hash --------------------------------------------------------------------------------------------
namespace Detail {
#ifdef __clang__
    #pragma clang diagnostic push
    #pragma clang diagnostic ignored "-Wc23-extensions"
#endif
    // this file's own text
    inline constexpr unsigned char wireSource[] = {
#embed "Wire.hpp"
    };
#ifdef __clang__
    #pragma clang diagnostic pop
#endif

    // FNV-1a over that text without its white space and its // comments: every change of a message, a limit or an
    // enumerator changes it, a new comment or another line break does not. (A string literal with "//" in it would be
    // cut there: this file has none.)
    consteval std::uint64_t sourceHash() {
        std::uint64_t hash{0xCBF2'9CE4'8422'2325ULL};
        bool          comment{};
        unsigned char before{};
        for(unsigned char const c : wireSource) {
            if(comment) {
                comment = c != '\n';
            } else if(c == '/' && before == '/') {
                comment = true;
                // the first '/' is in the hash already: every comment adds the same byte
            } else if(c > ' ') {
                hash = (hash ^ c) * 0x0000'0100'0000'01B3ULL;
            }
            before = comment ? static_cast<unsigned char>(0) : c;
        }
        return hash;
    }

    // FNV-1a on from `hash` over the 8 bytes of `value`, low byte first.
    consteval std::uint64_t mix(std::uint64_t hash,
                                std::uint64_t value) {
        for(std::size_t i = 0; i != 8; ++i) {
            hash = (hash ^ ((value >> (8U * i)) & 0xFFU)) * 0x0000'0100'0000'01B3ULL;
        }
        return hash;
    }

    // A container family that stands for every one in the shape: aglio's shape hash leaves capacities and type names
    // out, so a range is a range whatever holds it - and this one needs no heap and no SDK. A dynamic span, not a
    // std::array, a C array or a static-extent span: aglio hashes the count a type fixes (its reader takes no other),
    // which would put every capacity into the shape.
    struct ShapeFamily {
        template<typename T, std::size_t>
        using Vector = std::span<T const>;
        template<std::size_t>
        using String = std::span<char const>;
    };
}   // namespace Detail

// ---- the preamble ---------------------------------------------------------------------------------------------
/// The first 16 bytes each side sends on each channel: 8 that say "a Kvasir probe's protocol", then the schema hash,
/// low byte first. They are what makes a difference in the schema readable.
using Preamble = aglio::Preamble<"KvProbe\n">;

// ---- limits -----------------------------------------------------------------------------------------------------
namespace Limit {
    /// A frame's body. Every Request and Answer of a probe's (static) containers fits: Fits below.
    inline constexpr std::uint32_t frameBody{6144};
    /// Bytes one Access reads, and bytes one Access writes.
    inline constexpr std::size_t accessBytes{4096};
    inline constexpr std::size_t accessOps{32};
    inline constexpr std::size_t rawOps{64};
    inline constexpr std::size_t sequenceWords{16};
    inline constexpr std::size_t resetWrites{8};
    inline constexpr std::size_t registers{32};   // DCRSR.REGSEL 0..31
    inline constexpr std::size_t name{32};
    /// A firmware's build stamp (the probe's, in the Welcome and its Status): what cmake_git_version's fullVersion is,
    /// with a whole git hash.
    inline constexpr std::size_t build{128};
    /// Clients a probe serves at once.
    inline constexpr std::size_t sessions{4};
    /// Up rings, and down rings, of a control block the probe's RTT pump serves.
    inline constexpr std::size_t rttRings{8};
    /// Bytes of a ring in one RttData block, and of one RttWrite.
    inline constexpr std::size_t rttData{1024};
    /// Cores of a chip one profile samples.
    inline constexpr std::size_t cores{2};
    /// Addresses with their counts in one ProfileCounts block, and samples in one ProfileSamples block: neither block
    /// is longer than an RttData block.
    inline constexpr std::size_t profileCounts{120};
    inline constexpr std::size_t profileSamples{240};
    /// Bytes of the value a Wait looks at.
    inline constexpr std::size_t waitBytes{8};
    /// Bytes of one FlashData: a sector of the flash of every chip a probe knows.
    inline constexpr std::size_t flashData{4096};
    /// Sectors of one unit of a flashing (FlashBegun::block): what one FlashPlan names and one FlashVerify sums.
    inline constexpr std::size_t unitSectors{16};
}   // namespace Limit

/// A frame: the body's length as 32 bits, low byte first, then the body as aglio writes the message.
using Frame = Framing<Limit::frameBody>;

// ---- units ------------------------------------------------------------------------------------------------------
/// The frequency of SWCLK.
using KiloHertz = mp_units::quantity<mp_units::si::kilo<mp_units::si::hertz>, std::uint32_t>;
/// The probe's own time: since it started.
using ProbeTime = std::chrono::duration<std::uint64_t, std::micro>;
using Millis    = std::chrono::duration<std::uint32_t, std::milli>;
using Micros    = std::chrono::duration<std::uint32_t, std::micro>;
/// A clock of the target (its clk_sys).
using Hertz = mp_units::quantity<mp_units::si::hertz, std::uint32_t>;

// ---- what a request can fail with ---------------------------------------------------------------------------------
enum class Failure : std::uint8_t {
    badRequest,    // out of a limit, or not in this state (no Hello yet)
    notAttached,   // no target: Attach first
    unsupported,   // this probe cannot do that (a chip it does not know)
    // not now: the RTT pump reads another block, or the stream has no room for what was asked (RTT and profile
    // requests); for any other request about the target: another client flashes it (FlashBegin), or a debugger on
    // the probe's CMSIS-DAP writes to it - a client waits for the end of that and asks again. In a flashing of its own (FlashData, FlashVerify) what the request says
    // there
    busy,
    noRttBlock,   // no RTT control block with these buffers at the address given
    // what the target did (the debug port layer's errors)
    noAnswer,      // nothing acknowledges on the wire: no target, no power, not this protocol
    noPower,       // the debug domain does not power up
    wait,          // the target acknowledged WAIT for longer than the probe retries
    accessFault,   // the access port refused the access (the address, the size, a core in reset)
    parity,        // data damaged on the wire, at every speed the probe has
    protocol,      // the target answered what the protocol does not allow
    timeout,       // the target did not get there (a halt, a register, a reset)
    noReset,   // a Reset of the whole chip was made and the target answers, but its core shows none (DHCSR.S_RESET_ST):
    // a pulse of a line that is not wired to the chip does that
    notHalted,   // core registers of a core that runs
    flash,   // the flash does not hold what was programmed into it (FlashVerify: the unit's SHA-256 differs)
    flashBusy,   // FlashBegin: the flash part itself is still busy with what a flashing before gave it - nobody else has
    // the target, nothing was begun: ask again
    probe,        // the probe's own fault (its line driver lost samples)
    badSetting,   // a SettingsWrite with a field the probe does not take: `at` is its SettingField
    store,    // the probe's own store did not take what was written: nothing changed, write again
    locked,   // the chip's debug is locked by a debug key (RP2350): none was given, or not its key
    corrupt   // the bytes of a FlashData in the target's RAM are not what its CRC says: send that sector again
};

struct Refusal {
    Failure why{};
    /// In a request of several operations: the first that was not done (the ones before it were).
    std::uint8_t at{};
    bool         operator==(Refusal const&) const = default;
};

// ---- the small parts of messages ----------------------------------------------------------------------------------
enum class Chip : std::uint8_t {
    rp2350   // ADIv6, the debug port dormant after power-up, a Cortex-M33's access port per core
};

/// An RP2350's debug key: the 128-bit value of OTP key 5 or 6, 16 bits a row - [0] is KEYn_0, "Bits 15:0" of the key,
/// [7] KEYn_7, bits 127:112 (RP2350 datasheet, OTP_DATA KEY1_0 ... KEY6_7). The probe enters it bit 0 of [0] first
/// (3.5.9.2).
using DebugKey = std::array<std::uint16_t, 8>;

/// A reset of the whole chip (every kind but `system`) needs no Attach and brings the debug port up itself: it is the
/// lever on a target no attach gets through to. It ends a flashing that runs, whoever's.
enum class ResetKind : std::uint8_t {
    system,   // AIRCR.SYSRESETREQ: the core alone
    line,     // the target's reset line held low: the whole chip, its debug port with it
    debug,   // CTRL/STAT.CDBGRSTREQ, over the two debug wires: the whole chip but its debug port (RP2350 datasheet
    // 7.3.1, Table 560 "DEBUGGER RESET REQ"). For a target whose reset line is not wired
    rescue   // RP-AP CTRL.RESCUE_RESTART (RP2350 datasheet 3.5.8), over the two debug wires: as `debug`, and the boot
    // ROM stops before it runs anything of the flash, "even when system clocks are stopped". For an image that breaks
    // the chip at every boot: the core stands halted until a reset of another kind or a flashing
};

/// One operation of an Access, done in the order given.
enum class AccessKind : std::uint8_t {
    read,       // `size` bytes from `address`: appended to the answer's data
    write,      // the request's next `size` data bytes to `address`
    writeWord   // `value`, one 32-bit access (a peripheral's register)
};

struct AccessOp {
    AccessKind    kind{};
    std::uint32_t address{};
    std::uint32_t size{};    // read, write
    std::uint32_t value{};   // writeWord
    bool          operator==(AccessOp const&) const = default;
};

struct WriteWord {
    std::uint32_t address{};
    std::uint32_t value{};
    bool          operator==(WriteWord const&) const = default;
};

/// One transfer of the raw layer: the request byte's fields, and what a write sends.
struct RawOp {
    bool          accessPort{};
    bool          read{};
    std::uint8_t  address{};   // 0x0, 0x4, 0x8, 0xC
    std::uint32_t data{};
    bool          operator==(RawOp const&) const = default;
};

struct RawAnswer {
    std::uint8_t
         ack{};   // the three ACK bits as sampled: 1 OK, 2 WAIT, 4 FAULT, anything else no answer
    bool parityOk{};
    std::uint32_t data{};
    bool          operator==(RawAnswer const&) const = default;
};

struct CoreState {
    bool halted{};
    bool sleeping{};
    bool lockedUp{};
    bool operator==(CoreState const&) const = default;
};

/// What happened on the debug wires since the probe started.
struct Counters {
    std::uint32_t requests{};       // answered, whatever the answer
    std::uint32_t waits{};          // WAIT acknowledged by the target
    std::uint32_t accessFaults{};   // accesses the target's access port refused
    std::uint32_t parityErrors{};   // data damaged on the wires
    std::uint32_t noAnswers{};      // transfers nothing acknowledged
    std::uint32_t attaches{};       // times the debug port was brought up
    std::uint32_t slowerSteps{};    // times SWCLK was slowed for a target or a line that needed it
    bool          operator==(Counters const&) const = default;
};

enum class TargetChange : std::uint8_t {
    resetSeen,   // the core was reset by whomever
    linkLost,    // the target stopped answering
    linkBack,
    halted,   // the core the RTT pump reads through stopped (the pump looks at it with every pass)
    resumed
};

/// How the probe met a target whose bus was stuck: every access through a core's access port given up for a second,
/// and no client (a flashing, a CMSIS-DAP debugger) holding the target - the probe frees it by itself.
enum class FreeStep : std::uint8_t {
    debugReset,   // CTRL/STAT.CDBGRSTREQ freed it: the chip reset, its debug port kept
    resetLine,    // the debug reset did not: the reset line pulsed, the whole chip reset
    notFreed,     // neither did: the target was left as it was, the probe tries again later
    leftAlone   // nothing was tried: Attach::leaveStuck or ProbeSettings::leaveStuck says so. Told once a stretch
};

/// The last freeing of a stuck target in this run of the probe (Welcome, ProbeStatus): every client learns it at its
/// next connection, whether it has a stream or not - a client whose accesses fail connects again and again.
struct Freeing {
    std::uint32_t
              number{};   // the freeings tried in this run of the probe, this one counted: never 0
    FreeStep  step{};
    ProbeTime at{};   // the probe's time then (Welcome::uptime is its time now)
    bool      operator==(Freeing const&) const = default;
};

/// What started a run of the probe: the reset cause its chip names.
enum class StartedBy : std::uint8_t {
    unknown,
    powerOn,
    brownOut,
    resetLine,   // the probe's own reset pin
    watchdog,    // its watchdog's time ran out
    software,    // a reset of its own: a Reboot, an update, the end of a panic or a fault
    debugger     // a debugger on the probe's own debug port
};

/// How the probe's run before this one ended, as the records it left in its RAM say (they outlast every reset but the
/// loss of power).
enum class RunEnded : std::uint8_t {
    unknown,   // no record: power was off, or a reset from outside
    planned,   // a Reboot, an update, an image on trial given up
    panic,     // a check in the probe's own firmware failed
    fault,     // a processor fault
    starved    // a part of the probe stopped reporting (RunStart::part): its watchdog ended the run
};

/// What the RTT pump tells besides the rings' bytes.
enum class RttChange : std::uint8_t {
    reinit,   // a boot re-initialised the block: the pump's session is over; RttOpen again for the new boot
    offsetsOutOfRange,   // ring `ring`'s offsets are outside it: the pump has stopped
    blockGone,   // the block's id is not at its address any more (a boot ROM runs): the pump looks on
    blockBack,
    lost,   // `bytes` bytes left the target and are not told: a memory access failed behind their read offset
    gap,   // to one client: it was slower than the target logged and did not ask to hold it back - blocks went by
    heldInReset,   // the target's core is in a reset that does not end (or its memory answers with zeros since one):
    // nothing is read of its log, the pump looks on
    resetOver,   // behind heldInReset: the target's memory answers again
    mark   // the end of a drain or of a client's RTT: `bytes` is the number the answer carries, and what was read
           // until then was told before it
};

/// One ring as the control block described it when the pump opened it.
struct RttRing {
    std::uint32_t size{};
    std::uint32_t namePointer{};   // where its name is in the target, 0: it has none
    std::uint32_t flags{};
    bool          operator==(RttRing const&) const = default;
};

/// The words behind the RTT epoch as a session of the pump began, read with the epoch. The first two
/// (uc_log/detail/RttEpoch.hpp: the count of boots that logged with the mark of the boot that moved it last, and its
/// check): a client counts by them which boot the session's bytes are - also where it is handed them late, the target
/// booted on since. The next two, each XOR the epoch (uc_log/detail/BuildId.hpp), are the build id of the image that
/// booted: whose strings the session's records need, where the target was flashed since. An image without one leaves
/// what was there: `build` is another number at every boot then.
struct BootWords {
    std::uint32_t logged{};
    std::uint32_t check{};
    std::uint64_t build{};
    bool          operator==(BootWords const&) const = default;
};

/// Where they stand: right behind the epoch's word (RttOpen::epoch), one after the other.
inline constexpr std::uint32_t bootWordsOffset{4};

/// The epoch's word and those behind it, as read in one access.
inline constexpr std::size_t bootWordCount{5};

constexpr BootWords bootWordsOf(std::array<std::uint32_t,
                                           bootWordCount> const& words) {
    return {.logged = words[1],
            .check  = words[2],
            .build  = (std::uint64_t{words[4] ^ words[0]} << 32U) | (words[3] ^ words[0])};
}

/// What a client that asked for every byte names to come back to its place in the pump's stream (RttOpen): after it
/// closed RTT, and after its connection ended - every new connection of the same client does.
struct RttResume {
    std::uint64_t token{};   // RttOpened's
    /// The last block of the pump the client has (Block::position), and with it every block in front of it;
    /// nullopt: none of what it was handed. What stands behind it in the place is handed out (again).
    std::optional<std::uint64_t> last{};
    bool                         operator==(RttResume const&) const = default;
};

enum class SessionChange : std::uint8_t {
    joined,
    left,
    attached,   // (re)attached the target
    detached,
    resetBegin,   // a client's reset of the target begins: what follows on the wire is its doing
    resetEnd,
    flashBegin,   // a client writes the target's flash from here on: the core is halted, the target is its alone
    // ... until here, every unit of the image and its first sector verified (FlashEnded free of a fault): the chip
    // was reset by the probe (FlashEnd), a new image may run
    flashEnd,
    // ... until here, and the flashing, having begun to erase or program, did not end so: a fault, its client gone,
    // the link to the target lost. What the flash holds is not an image (its first sector may be erased): a client
    // told this starts no firmware check and takes up no RTT until a flashEnd or a resetEnd follows. The probe tells
    // that resetEnd itself, from the same client, right behind it where its closing reset let core 0 run
    // (flashRunsAfterFailure; a FlashEnd that did not ask to halt): the target runs what the boot ROM finds
    flashFailed
};

/// Where a client's place begins against the records the target writes into its up rings (RttOpened::start). A new
/// place begins at the last point where every up ring stood at a record boundary, as far as the probe can know one: the
/// session's beginning, or behind the last pass that read every ring up to its write offset. That a write offset
/// stands behind a whole record holds as far as the firmware publishes its records whole: a record written in pieces
/// (uc_log's LossPolicy::Silent, a record longer than the staging) moves it between them, and a pass that ends there
/// ends inside the record although it caught up - the probe cannot see that.
enum class PlaceStart : std::uint8_t {
    // a place the client had before: it goes on where it was
    kept,
    // at a record boundary of every up ring; it can begin in front of the stream's head (the blocks behind it are
    // handed to this client too)
    record,
    // the session's beginning, on read offsets a reader before it left (one this probe does not know of, or its own
    // last session, which stopped inside a record): a ring's first bytes may be the tail of a record
    readBefore,
    // the stream's head: the target logs faster than the probe catches up, and the blocks behind the last boundary
    // are gone - a ring's first bytes may be the tail of a record
    behind
};

/// What a Wait waits for: the value at its address, under its mask, compared without a sign.
enum class WaitFor : std::uint8_t {
    changed,   // another value than at the request
    equal,     // `value`
    notEqual,
    below,
    above
};

enum class ProfileMode : std::uint8_t {
    counts,   // how often each address was sampled (ProfileCounts): nothing sampled goes untold
    samples   // every sample in the order taken (ProfileSamples): a burst is taken when the stream has room for it
};

enum class ProfileEnd : std::uint8_t {
    stopped,   // ProfileStop
    timeUp     // the time asked for is over
};

/// An address a profile sampled, and how often since the block that named it last.
struct PcCount {
    std::uint32_t pc{};
    std::uint32_t count{};
    bool          operator==(PcCount const&) const = default;
};

/// What a profile did on one core. `samples` is `none`, `uncounted` and every count told, together.
struct ProfileTotals {
    std::uint8_t  core{};
    std::uint64_t samples{};   // reads of the core's sampled program counter (DWT_PCSR)
    /// Of them 0xFFFFFFFF, no address: the core is in Debug state, has none of an instruction to give, or its trace
    /// unit was switched off under the profile (the probe then switches it on again).
    std::uint64_t none{};
    /// Of them in no count: the probe's table had no room. None while the probe is right.
    std::uint32_t uncounted{};
    std::uint32_t
      failed{};   // bursts the target did not answer (a reset, a core held in reset): tried again
    bool operator==(ProfileTotals const&) const = default;
};

/// How a probe takes its address on the network.
enum class AddressMode : std::uint8_t {
    dhcp,   // asked for (DHCP)
    fixed   // ProbeSettings' address, prefix and gateway
};

/// An IPv4 address, its first octet first: 192.0.2.7 is {192, 0, 2, 7}.
struct Ipv4 {
    std::array<std::uint8_t, 4> octets{};
    bool                        operator==(Ipv4 const&) const = default;
};

/// The fields of ProbeSettings in their order: what a refusal of a SettingsWrite names (Refusal::at with
/// Failure::badSetting).
enum class SettingField : std::uint8_t {
    hostname,
    addressMode,
    address,
    prefix,
    gateway,
    swdClockMost,
    leaveStuck
};

/// Why a probe restarts (ProbeRestart).
enum class Restart : std::uint8_t {
    asked,   // a client's Reboot
    update   // a new firmware was written and is tried now (uc_log/probe/Update.hpp)
};

// ---- a flashing (FlashBegin to FlashEnd) ------------------------------------------------------------------------
/// Where FlashBegun::size comes from.
enum class FlashSizeFrom : std::uint8_t {
    row,      // the probe's row for the part's JEDEC id (the part's datasheet)
    stated,   // FlashBegin::size: what the client was told (a firmware tree's flash length)
    proven,   // read by the probe: two sectors that far apart from the flash's start read differently
    // nothing says it: `size` is 0, and a FlashPlan of a unit the probe cannot prove inside the chip by reading
    // (a pair of sectors whose CRCs differ) is refused (badRequest)
    unknown
};

/// Which of the chip's clocks a flashing runs at, lowest first: a failure behind a raise goes one down.
enum class FlashRung : std::uint8_t {
    asFound,   // what the chip's reset left
    rosc,      // clk_sys on the ring oscillator, its divider lowered
    pll        // clk_sys from a PLL on the crystal
};

/// How the flash is read (the RP2350 boot ROM's flash_select_xip_read_mode, RP2350 datasheet 5.4.8.14, mode 0 to 3).
enum class FlashReadMode : std::uint8_t {
    read03h,   // serial address, serial data
    fast0Bh,   // serial, 8 wait cycles
    dualBBh,   // dual-IO
    quadEBh    // quad-IO
};

/// How the sectors of half a unit (8 sectors) are erased (FlashPlanned::erase).
enum class FlashErase : std::uint8_t {
    none,      // nothing of this half is written
    sectors,   // each wanted sector by its own sector erase (20h)
    half,   // the half by one 32 KiB block erase (52h): every sector of the image in it is wanted
    block   // the unit by one 64 KiB block erase (D8h), both halves say so: every sector of the image in it is wanted
};

/// Where a flashing failed (FlashFault).
enum class FlashStage : std::uint8_t {
    plan,   // reading the flash for the plan or a sum failed (the target's DMA or SHA-256 block said an error)
    staged,   // a sector's bytes did not arrive whole in the target's RAM (corrupt, sent again: corrupt again)
    erase,     // an erase did not return within its bound, or changed nothing (a protected block)
    program,   // a program did not return within its bound
    verify,   // a unit's SHA-256 still differed after it was planned, sent and verified again twice
    unverified,   // the flashing ended before every unit and the first sector were verified
    busy          // the flash part stayed busy
};

/// A SHA-256 sum, its first byte first (FIPS 180-4's H0 high byte first).
using Sha256Sum = std::array<std::uint8_t, 32>;

/// What failed in a flashing, as far as the probe saw it.
struct FlashFault {
    std::uint32_t address{};   // the unit's address, or the sector's
    FlashStage    stage{};
    Sha256Sum expected{};   // the client's sum of the unit (FlashVerify); 0 where none was compared
    Sha256Sum found{};      // the target's
    /// The flash part's status registers 1, 2 and 3 (05h, 35h, 15h: W25Q32JV "Read Status Register-1 (05h), Status
    /// Register-2 (35h) & Status Register-3 (15h)") when it failed; 0 where none could be read.
    std::array<std::uint8_t, 3> status{};
    /// Where core 0 stood in a routine that did not return in its bound.
    std::optional<std::uint32_t> pc{};
    bool                         operator==(FlashFault const&) const = default;
};

/// Where a flashing's time went, from its FlashBegin to its FlashEnd.
struct FlashTimes {
    Micros open{};   // the target made ready (reset, the part ready, the clock measured and raised)
    Micros plan{};   // the FlashPlans: the flash hashed, blanks proven
    Micros erase{};      // erase calls running
    Micros program{};    // program calls running
    Micros verify{};     // the SHA-256 passes
    Micros staging{};    // sectors written into the target's RAM
    Micros chipIdle{};   // between the first erase and the last program, no call running
    bool   operator==(FlashTimes const&) const = default;
};

/// A FlashSync works on the flashing for at most this long before it answers.
inline constexpr Millis flashSyncMost{100};

/// A flashing that finds no sector of the image to write writes nothing - not even the image's first sector, which a
/// flashing erases first and programs last otherwise. True: every flashing erases and programs that sector (one more
/// erase of it a flashing; nothing can be cut where nothing is written). Both ends read it: the probe wants the sector,
/// the client sends it.
inline constexpr bool flashFirstSectorAlways{false};

/// A flashing that fails, or whose client goes, lets core 0 run behind the probe's closing reset of the chip: an image
/// whose first sector the flashing erased does not boot, one it never got to erase runs again by itself. False: core
/// 0 stays halted at its reset vector until the next flashing or a Reset. The probe reads it for a flashing whose
/// client went, the client for its FlashEnd behind a failure (FlashEnd::halt).
inline constexpr bool flashRunsAfterFailure{true};

// ---- the messages -------------------------------------------------------------------------------------------------
template<typename C>
struct Wire {
    template<typename T, std::size_t N>
    using Vector = typename C::template Vector<T, N>;
    template<std::size_t N>
    using String = typename C::template String<N>;

    // ---- answers
    struct Done {
        bool operator==(Done const&) const = default;
    };

    /// Why the probe's run began, the same for as long as it runs.
    struct RunStart {
        StartedBy by{};
        RunEnded  before{};
        std::uint32_t
          failures{};   // runs in a row that ended in a panic, a fault or starved, the one before counted
        // of a panic or a fault: the core it was on, where, and its number (a panic's cause, a fault's CFSR)
        std::uint8_t        core{};
        std::uint32_t       pc{};
        std::uint32_t       code{};
        String<Limit::name> part{};   // starved: which part of the probe
        std::optional<ProbeTime>
             lasted{};   // how long that run had lasted, where its record says so
        bool operator==(RunStart const&) const = default;
    };

    struct Welcome {
        std::uint16_t session{};
        std::uint32_t serial{};
        /// Drawn when the probe started, the same on every connection until it starts again: a client that finds
        /// another one than before talks to a probe that restarted, and everything that probe held for it - read from
        /// the target and not delivered, its place in the stream (RttOpened::token) - is gone.
        std::uint32_t        run{};
        String<Limit::build> build{};   // the firmware's build stamp
        ProbeTime            uptime{};
        /// The probe's last freeing of a stuck target in this run; nullopt: none.
        std::optional<Freeing> freed{};
        RunStart               start{};
        bool                   operator==(Welcome const&) const = default;
    };

    struct Attached {
        std::uint32_t dpidr{};
        std::uint32_t cpuid{};
        KiloHertz     speed{};
        bool          operator==(Attached const&) const = default;
    };

    struct Accessed {
        /// What the reads read, one after the other.
        Vector<std::byte, Limit::accessBytes> data{};
        bool                                  operator==(Accessed const&) const = default;
    };

    struct RegisterValues {
        /// One per bit set in the request, lowest first.
        Vector<std::uint32_t, Limit::registers> values{};
        bool                                    operator==(RegisterValues const&) const = default;
    };

    struct Transferred {
        Vector<RawAnswer, Limit::rawOps> answers{};
        bool                             operator==(Transferred const&) const = default;
    };

    struct RttOpened {
        /// The number of the pump's session that runs now (sessions count from the probe's start; the RttSession
        /// block of that number is its beginning in the stream).
        std::uint32_t session{};
        /// The RTT epoch the pump's session began with; `fenced` false: no epoch fences it (the image has none, or it
        /// could not be read).
        std::uint32_t epoch{};
        bool          fenced{};
        /// The words behind the epoch as that session began; nullopt: not fenced, or they could not be read.
        std::optional<BootWords> boots{};
        /// The epoch stayed odd - a boot that died in its init: the bytes skipped unread then.
        std::optional<std::uint32_t>     staleSkipped{};
        Vector<RttRing, Limit::rttRings> up{};
        Vector<RttRing, Limit::rttRings> down{};
        /// Bytes of each up ring told on the stream in front of where a client with a new place begins (counted since
        /// the pump's session opened): its first RttData of each ring has this offset.
        Vector<std::uint32_t, Limit::rttRings> told{};
        /// The name of this client's place in the pump's stream, for a client that asked for every byte: what it
        /// names to come back to it (RttResume). 0: no place is kept for it.
        std::uint64_t token{};
        /// The client is at a place it had before (it named its token, or asked again while it reads): what stands
        /// there comes first - and `told` does not describe it; where a session of the pump begins in it, an
        /// RttSession block says so. False: a new place, which begins behind `told`.
        bool resumed{};
        /// Where this client's first bytes of each ring stand against the target's records (PlaceStart).
        PlaceStart start{};
        bool       operator==(RttOpened const&) const = default;
    };

    struct RttWritten {
        std::uint16_t taken{};   // bytes the down ring had room for
        bool          operator==(RttWritten const&) const = default;
    };

    struct RttDrained {
        /// The stream tells an RttEvent `mark` with this number behind everything the drain read: a client has it
        /// all once it has read that block.
        std::uint32_t mark{};
        /// False: the rings held more than the stream had room for (or the target logs on): drain again.
        bool complete{};
        bool operator==(RttDrained const&) const = default;
    };

    struct RttClosed {
        /// The stream tells an RttEvent `mark` with this number as the last block of the pump this client is handed:
        /// what the probe had read until the close is in front of it. 0: the client had no RTT open, no mark follows.
        std::uint32_t mark{};
        bool          operator==(RttClosed const&) const = default;
    };

    struct Waited {
        bool          met{};     // false: the time ran out first
        std::uint64_t first{};   // the value at the request, under the mask
        std::uint64_t last{};    // and at the look that ended the wait
        ProbeTime     waited{};
        std::uint32_t looks{};   // reads of the value
        bool          operator==(Waited const&) const = default;
    };

    struct ProfileStarted {
        std::uint32_t run{};   // what the stream's Profile blocks of it carry; never 0
        bool          operator==(ProfileStarted const&) const = default;
    };

    struct ProfileStopped {
        /// The profile that ends: what it has not told yet follows on the stream, then a ProfileEnded with this
        /// number. 0: no profile of this client runs (one that ended by itself has told its ProfileEnded).
        std::uint32_t run{};
        bool          operator==(ProfileStopped const&) const = default;
    };

    struct FlashBegun {
        /// Where the chip's flash begins in the target's memory.
        std::uint32_t base{};
        /// The bytes of one of its sectors: what one FlashData writes, at a multiple of it from `base` on.
        std::uint32_t sector{};
        /// The bytes of a unit: what one FlashPlan names and one FlashVerify sums, at a multiple of it from `base` on;
        /// Limit::unitSectors sectors or fewer.
        std::uint32_t block{};
        /// The bytes of the flash (`sizeFrom`): a byte of an image at or beyond `base` + `size` is not sent.
        std::uint32_t size{};
        FlashSizeFrom sizeFrom{};
        /// The part's JEDEC id (9Fh: manufacturer, memory type, capacity).
        std::array<std::uint8_t, 3> jedec{};
        /// Units whose sectors the probe stages at once in the target's RAM: a client sends FlashData of at most this
        /// many units whose stages are not free again (FlashSync's `pending`).
        std::uint8_t slots{};
        /// The longest the probe can take to answer a request of this flashing (a call that runs to its bound, the
        /// request's own deadline): a client that hears nothing for this long, or whose FlashSync shows no progress
        /// for this long, has lost the flashing.
        Millis        patience{};
        FlashRung     rung{};
        Hertz         clkSys{};   // as measured
        FlashReadMode readMode{};
        std::uint8_t  divisor{};   // the flash clock: clk_sys / divisor
        bool          operator==(FlashBegun const&) const = default;
    };

    struct FlashPlanned {
        /// Bit n: sector n of the unit is erased and wants its FlashData - one whose CRC differed, and every sector of
        /// the image under a larger erase (`erase`). A sector the image does not have is never wanted.
        std::uint16_t wanted{};
        /// How each half of the unit (sectors 0-7, 8-15) is erased.
        std::array<FlashErase, 2> erase{};
        bool                      operator==(FlashPlanned const&) const = default;
    };

    struct FlashStored {
        bool operator==(FlashStored const&) const = default;
    };

    struct FlashSynced {
        /// Units of the flashing whose sectors are stored and not all programmed yet - each holds a stage - and one
        /// more while a call of the chip runs that belongs to none of them. 0: every stored sector is programmed, the
        /// flash is readable, FlashVerify is taken.
        std::uint8_t pending{};
        bool         operator==(FlashSynced const&) const = default;
    };

    struct FlashVerified {
        bool operator==(FlashVerified const&) const = default;
    };

    struct FlashEnded {
        /// A call of the chip still runs: nothing else of this answer counts, the flashing goes on ending - ask again.
        bool          pending{};
        std::uint32_t sectors{};         // sectors of the image the FlashPlans named
        std::uint32_t equal{};           // of them left as they were
        std::uint32_t programmed{};      // erased and programmed
        std::uint32_t erasedSectors{};   // erase commands of each kind
        std::uint32_t erasedHalves{};
        std::uint32_t erasedBlocks{};
        std::uint32_t
          retries{};   // units planned, sent and verified again behind a FlashVerify refused (flash)
        FlashRung rung{};   // the clock the flashing ended at
        /// A sum differed in the read mode of FlashBegun and matched in the base mode (03h, divisor 4 or more): the
        /// flashing read in that from there.
        bool readFellBack{};
        /// A unit of content that is not one byte over and over matched its sum: the read path has a positive
        /// control. False only for an image of constant content on a chip without any other.
        bool                      control{};
        FlashTimes                times{};
        std::optional<FlashFault> fault{};   // nullopt: every unit and the first sector verified
        bool                      operator==(FlashEnded const&) const = default;
    };

    struct ProbeStatus {
        std::uint32_t          serial{};
        String<Limit::build>   build{};
        ProbeTime              uptime{};
        std::uint8_t           sessions{};
        bool                   attached{};
        std::uint32_t          dpidr{};
        KiloHertz              speed{};
        Counters               counters{};
        std::optional<Freeing> freed{};   // as in Welcome
        bool                   operator==(ProbeStatus const&) const = default;
    };

    /// How much of a core's stack was ever in use, in bytes.
    struct StackUse {
        std::uint32_t used{};
        std::uint32_t size{};
        bool          operator==(StackUse const&) const = default;
    };

    /// How the probe itself does: counts since its start, never rates - two answers and the time between them (`at`)
    /// give those. The counts go round at 2^32: only the difference of two answers minutes apart is a number.
    struct ProbeHealth {
        ProbeTime     at{};         // the probe's time as this was counted
        std::uint32_t turns{};      // of the loop that serves the clients and reads the target
        std::uint32_t netTurns{};   // of the loop that carries the network and USB
        std::uint32_t looks{};      // of the RTT pump at the target's rings
        std::uint32_t
          heldBack{};   // turns the pump had to leave out: the stream had no room, its clients were behind
        std::uint32_t
          untold{};   // blocks and events that found no room on their way to a client: never expected
        // the debug wires' line driver: every burst it did not finish was done again
        std::uint32_t burstsTimedOut{};
        std::uint32_t samplesLost{};
        std::uint32_t dmaStuck{};   // times a DMA channel of it did not stop when told to
        Vector<StackUse, Limit::cores> stacks{};   // the probe's own cores, core 0 first
        bool                           operator==(ProbeHealth const&) const = default;
    };

    /// What a probe keeps across its restarts. A probe that has none stored, or a store it cannot read, has its
    /// defaults.
    struct ProbeSettings {
        /// Its name on the network (mDNS: "<hostname>.local"): 1 to Limit::name letters, digits and '-', neither
        /// first nor last a '-' (a DNS label).
        String<Limit::name> hostname{};
        AddressMode         mode{};
        /// With AddressMode::fixed: the address, the length of the network's prefix (1 to 30: 24 is the mask
        /// 255.255.255.0) and the gateway, 0.0.0.0 for none, else inside the network. Kept as they are under
        /// AddressMode::dhcp.
        Ipv4         address{};
        std::uint8_t prefix{};
        Ipv4         gateway{};
        /// SWCLK never above this, whatever an Attach asks: what the wiring between probe and target takes.
        KiloHertz swdClockMost{};
        /// The probe never resets a stuck target by itself, whoever is attached (Attach::leaveStuck, for good). It
        /// counts as soon as it is stored.
        bool leaveStuck{};
        bool operator==(ProbeSettings const&) const = default;
    };

    /// The settings stored, and the ones the probe runs with. A stored setting that differs from the running one
    /// takes effect with the next start (Reboot), the SWD clock's at once; one the probe cannot apply on its board
    /// stays different.
    struct SettingsState {
        ProbeSettings stored{};
        ProbeSettings running{};
        bool          operator==(SettingsState const&) const = default;
    };

    // ---- requests: each names its answer
    /// The first request of a control channel.
    struct Hello {
        using Reply = Welcome;
        String<Limit::name>
             client{};   // who asks, for the other clients' SessionEvents and the probe's own log
        bool operator==(Hello const&) const = default;
    };

    /// The target woken, powered up and identified; a target another client attached is checked and taken as it is.
    /// `debugKey`: entered into the chip right behind the debug port's power-up, before its cores' memory is read.
    /// The last key that opened the chip is the probe's for its target, entered again at every attach of the port
    /// after that (a reset by the line, a target that was gone); a key that does not open it is not kept, and the
    /// one before goes back in. A chip whose debug stays locked: Failure::locked.
    struct Attach {
        using Reply = Attached;
        Chip         chip{};
        std::uint8_t core{};       // which of the chip's cores the memory and core requests mean
        KiloHertz    speedCap{};   // SWCLK never above this
        std::optional<DebugKey> debugKey{};
        /// The probe does not reset this target by itself when its bus is stuck (Freeing): for a target whose clocks
        /// stop on purpose, or one whose stuck state is to be looked at. FreeStep::leftAlone says when it would have.
        /// It holds while a client that asked for it is connected, and behind it until another client attaches without
        /// it - not in the first seconds, in which a client that lost its connection comes back.
        bool leaveStuck{};
        bool operator==(Attach const&) const = default;
    };

    /// The probe off the target's pins until the next Attach.
    struct Detach {
        using Reply                          = Done;
        bool operator==(Detach const&) const = default;
    };

    /// Target memory, several operations in one round trip. A read of DHCSR (0xE000EDF0) shows S_RESET_ST once to
    /// each client after a reset of the core, whoever's read cleared the bit in the target: the probe keeps it for
    /// every client. Nothing else the probe answers takes it away. A core that stays in its reset shows it at every
    /// read, once the probe's reads have shown it for 300 ms.
    struct Access {
        using Reply = Accessed;
        Vector<AccessOp, Limit::accessOps> ops{};
        Vector<std::byte, Limit::accessBytes>
             data{};   // what the writes write, one after the other
        bool operator==(Access const&) const = default;
    };

    struct Halt {
        using Reply                        = Done;
        bool operator==(Halt const&) const = default;
    };

    struct Go {
        using Reply                      = Done;
        bool operator==(Go const&) const = default;
    };

    struct CoreStatus {
        using Reply                              = CoreState;
        bool operator==(CoreStatus const&) const = default;
    };

    /// Core registers of a halted core: bit n of `which` asks for DCRSR.REGSEL n (0-12 R0-R12, 13 SP, 14 LR, 15 the
    /// address the core goes on at, 16 xPSR, 17 MSP, 18 PSP, 20 CONTROL and the masks).
    struct ReadRegisters {
        using Reply = RegisterValues;
        std::uint32_t which{};
        bool          operator==(ReadRegisters const&) const = default;
    };

    struct WriteRegister {
        using Reply = Done;
        std::uint8_t  index{};
        std::uint32_t value{};
        bool          operator==(WriteRegister const&) const = default;
    };

    struct ClearBreakpoints {
        using Reply                                    = Done;
        bool operator==(ClearBreakpoints const&) const = default;
    };

    /// `before` is written first (what a chip needs set for its reset to reach everything) - not for a reset of the
    /// whole chip (every kind but `system`): that one needs none of it, and it is what frees a target whose bus refuses
    /// those writes (the probe's Service.hpp). Answered when the target answers again - with `system` halted at its
    /// reset vector where `haltAtVector` asks it, with `rescue` halted in the boot ROM always. Failure::noReset: the
    /// target answers, but was not reset.
    struct Reset {
        using Reply = Done;
        ResetKind                             kind{};
        bool                                  haltAtVector{};   // system
        Millis                                low{};            // line: how long it is held
        Vector<WriteWord, Limit::resetWrites> before{};
        bool                                  operator==(Reset const&) const = default;
    };

    /// The raw layer: debug port and access port transfers as they are, each answered as the line answered it. The
    /// probe retries nothing here and keeps no account of what they change (SELECT, the sticky flags).
    struct Transfer {
        using Reply = Transferred;
        Vector<RawOp, Limit::rawOps> ops{};
        bool                         operator==(Transfer const&) const = default;
    };

    /// The raw layer: `bits` bits driven as they are, bit 0 of the first word first (a line reset, a wake-up).
    struct Sequence {
        using Reply = Done;
        std::uint16_t                               bits{};
        Vector<std::uint32_t, Limit::sequenceWords> words{};
        bool                                        operator==(Sequence const&) const = default;
    };

    struct Status {
        using Reply                          = ProbeStatus;
        bool operator==(Status const&) const = default;
    };

    struct Health {
        using Reply                          = ProbeHealth;
        bool operator==(Health const&) const = default;
    };

    /// The probe reads the target's RTT rings itself, as fast as its wires go, while a client has RTT open, and tells
    /// their bytes on the stream of each (RttData). One pump a probe: the first client opens it, a client that names
    /// the same block joins it, another block is refused (busy) while a client that is there reads it. A ring's read
    /// offset moves only past bytes the probe holds for its clients.
    ///
    /// A client that asks for every byte has a place in the pump's stream that outlives its connection: what it has
    /// not acknowledged (StreamAck) stands there, and what the pump reads for other clients while it is away. It
    /// comes back to it by `resume`; the probe drops a place whose client stays away (after minutes - or sooner,
    /// once what is kept leaves the pump no room to read for the clients that are there).
    ///
    /// One whose connection goes while it has RTT open (a printer killed, a network cut - not one that sent RttClose,
    /// unless that close was for a reset's pause it did not come back from: RttClose::resetPause) is read for while it
    /// is away: the pump goes on into its place, also into the next session behind a boot, which
    /// the probe then begins itself. That ends when the client is back, when the place is dropped, when the stream
    /// holds all it can (the pump waits then, in the same session, and lets the target go: the rest stays in the
    /// target's rings), or when the session ends otherwise. Meanwhile the probe listens at `announced` for a reset the
    /// firmware announces, as the printer does: it answers it, stays off the target for the pause asked, and begins
    /// the next session once the boot has set its block up.
    struct RttOpen {
        using Reply = RttOpened;
        std::uint32_t block{};     // the control block's address (the map's)
        std::uint8_t  buffers{};   // its up and down buffers together
        std::uint32_t epoch{};     // the address of the image's RTT epoch, 0: it has none
        /// The address of the image's announced-reset block (`kvasir_announced_reset`, host_rtt/AnnouncedReset.hpp),
        /// 0: it has none. The probe uses it only while it reads for this client away.
        std::uint32_t announced{};
        /// Hold the target's rings back while this client does not have what the probe read (the target then counts
        /// what it cannot log). False: what this client is too slow for goes by, counted (RttChange::gap). One that
        /// takes nothing at all for seconds while another client reads loses its stream channel, and its place once
        /// the pump needs the room.
        bool lossless{};
        /// The place this client had; nullopt, or a token the probe keeps no place for: a new one.
        std::optional<RttResume> resume{};
        /// The client replaced the boot itself (its reset, its flashing): a new place begins at the beginning of the
        /// session that runs, as far as the stream still holds it - the boot's first bytes are this client's even
        /// where passes for another client (one that reads, one away) read them first. False: a new place that joins
        /// a running session begins behind its last pass that ended on a record boundary.
        bool fromBeginning{};
        bool operator==(RttOpen const&) const = default;
    };

    /// Bytes into a down ring, as many as it has room for.
    struct RttWrite {
        using Reply = RttWritten;
        std::uint8_t                      ring{};
        Vector<std::byte, Limit::rttData> data{};
        bool                              operator==(RttWrite const&) const = default;
    };

    /// Every up ring read whole, now (the end of a session: each ring up to its write offset, a record boundary),
    /// and a mark told behind it - as far as the stream has room: with none for a pass nothing is read, the mark stands
    /// behind what the stream holds and the answer says "not all". Refused (busy) only without room for the mark.
    struct RttDrain {
        using Reply                            = RttDrained;
        bool operator==(RttDrain const&) const = default;
    };

    /// This client is handed nothing the pump reads from now on: what was read before is still told to it, then a
    /// mark (RttClosed). The pump reads only while a client has RTT open or is read for away (RttOpen) - with the last
    /// one closed nothing is read from the target, and what the firmware logs waits in its rings. The place of a client
    /// that asked for every byte is kept (RttOpen::resume). Refused (busy) while the stream has no room for the mark.
    struct RttClose {
        using Reply = RttClosed;
        /// The client closes to answer a reset the firmware announced (drained, closed, the control block's id
        /// cleared, acked) and stays off the target for this long; it comes back on its place behind that. Not back by
        /// then, it is read for as one whose connection went with RTT open - the boot behind the reset from the pause's
        /// end, its block armed and its resets answered once a grace for the client's own return is over too. 0: it
        /// closes for good (its stop, its flashing): not read for.
        Millis resetPause{};
        /// A connection without RTT open names the place its client had on an earlier one (RttOpened::token): that
        /// place is closed for good - a printer stopped in a reset's pause, or one that flashes or resets the target
        /// before it opens RTT again, is not read for in its stead. 0: this connection's own RTT.
        std::uint64_t place{};
        bool          operator==(RttClose const&) const = default;
    };

    /// Answered when the `size` bytes at `address` (a number, low byte first), under `mask`, are what is waited for -
    /// or when `timeout` is over. The probe looks with every pass of its loop, between its other work, and serves
    /// its other clients meanwhile; this client's next requests wait behind the answer. A value that is as waited for
    /// at the request is answered at once (`changed` never is: it compares with that value). A look the target does
    /// not answer ends the wait with that failure.
    struct Wait {
        using Reply = Waited;
        std::uint32_t address{};
        std::uint8_t  size{};   // 1 to Limit::waitBytes
        std::uint64_t mask{};
        WaitFor       what{};
        std::uint64_t value{};   // not for `changed`
        Millis        timeout{};
        bool          operator==(Wait const&) const = default;
    };

    /// The program counter of the cores in `cores` sampled between the probe's other work, as fast as its wires go,
    /// and told on this client's stream (ProfileCounts or ProfileSamples, at the end ProfileEnded). The probe sets
    /// DEMCR.TRCENA for it and leaves it set. One profile a probe: refused (busy) while another runs or still tells.
    struct ProfileStart {
        using Reply = ProfileStarted;
        std::uint8_t cores{};   // bit n: the chip's core n
        ProfileMode  mode{};
        Millis       duration{};   // 0: until ProfileStop, or until the client is gone
        bool         operator==(ProfileStart const&) const = default;
    };

    struct ProfileStop {
        using Reply                               = ProfileStopped;
        bool operator==(ProfileStop const&) const = default;
    };

    /// A flashing: the target's flash made ready (core 0 halted, the chip's flash routines found, the flash part
    /// ready, the chip's clock measured and raised); from a client attached to core 0 (badRequest else). From here to
    /// the FlashEnd the target is this client's alone: the RTT pump reads nothing and a profile ends, the others are
    /// told (SessionChange::flashBegin) and what they ask of the target is refused (busy). What the target's RAM and
    /// its cores' registers held is lost. One flashing a probe: refused (busy) while another client flashes, and
    /// (flashBusy) while the flash part stays busy with work it was given before (a client asks again either way).
    /// A flashing whose plans want nothing and that ends there has changed nothing: the FlashPlans alone compare an
    /// image with the flash (FlashEnded::sectors against ::equal). Refused for another
    /// reason: nothing was written, the target reset to run its image, the others told flashEnd. A client that goes
    /// away before its FlashEnd, or whose link to the target is lost: the probe ends the flashing by itself as a
    /// FlashEnd would, and the others are told flashFailed where it had begun to erase or program.
    ///
    /// The order of a flashing, every request answered without the probe waiting for the chip (a call of the chip
    /// runs while the probe takes the next request; the probe works on it whenever it is asked anything):
    /// - a FlashPlan for every unit of the image, all of them before the first FlashData;
    /// - the FlashData of every wanted sector but the image's first (its lowest), of at most FlashBegun::slots units
    ///   whose stages are not free again: a unit is erased and programmed once all its wanted sectors are stored;
    /// - FlashSync until nothing is pending;
    /// - a FlashVerify of every unit, the image's first sector left out of its unit's sum; one refused (flash): its
    ///   FlashPlan, FlashData, FlashSync and FlashVerify again;
    /// - the FlashData of the image's first sector, FlashSync, its own FlashVerify (that sector alone): the image's
    ///   first sector is erased by the flashing's first erase and programmed last, once every unit matched - a
    ///   flashing cut before leaves no first sector, and so nothing that boots half an image;
    /// - FlashEnd, asked again while it answers `pending`: always, behind any failure too.
    struct FlashBegin {
        using Reply = FlashBegun;
        /// The flash's size as the client was told it (a firmware tree's flash length); nullopt: not told. A part the
        /// probe has a row for has its row's size.
        std::optional<std::uint32_t> size{};
        bool                         operator==(FlashBegin const&) const = default;
    };

    /// What of the unit at `address` (a multiple of FlashBegun::block from FlashBegun::base on) is written: bit n of
    /// `present` is its sector n in the image, `crcs` the zlib CRC-32 of each of them in rising order. The probe
    /// hashes those sectors in the flash, proves a sector of the unit the image does not have blank before an erase
    /// over it, decides each half's erase (FlashPlanned) and changes nothing. The first FlashPlan of an image is its
    /// lowest unit; after the first FlashData only a unit whose FlashVerify was refused (flash) is planned again, with
    /// nothing of it stored or in a call. Never `busy`. Refused (badRequest) off a unit, outside the flash, with
    /// `crcs` not one for each bit of `present`, or in another order.
    struct FlashPlan {
        using Reply = FlashPlanned;
        std::uint32_t                             address{};
        std::uint16_t                             present{};
        Vector<std::uint32_t, Limit::unitSectors> crcs{};
        bool                                      operator==(FlashPlan const&) const = default;
    };

    /// One sector into its stage in the target's RAM: `address` a sector of a unit planned that wants it, `data` a
    /// whole sector (the client fills up an image's last one), `crc` its zlib CRC-32. Answered once the bytes are in
    /// the target's RAM with that CRC (corrupt: they are not - send it again); the unit is erased and programmed by
    /// the probe from there. The first FlashData of a flashing ends its planning: if any sector is wanted, the
    /// image's first sector is wanted too (and erased first). Refused (badRequest) without a FlashBegin, off a sector,
    /// for a sector no plan wants, or with less or more than a sector; (busy) while FlashBegun::slots units hold a
    /// stage and this sector's unit none.
    struct FlashData {
        using Reply = FlashStored;
        std::uint32_t                       address{};
        std::uint32_t                       crc{};
        Vector<std::byte, Limit::flashData> data{};
        bool                                operator==(FlashData const&) const = default;
    };

    /// The flashing worked on for flashSyncMost at most - less where a unit's program ends or nothing is left to do:
    /// what is pending then.
    struct FlashSync {
        using Reply                             = FlashSynced;
        bool operator==(FlashSync const&) const = default;
    };

    /// The unit at `address` (bit n of `present`: its sector n) read from the flash by the target and summed
    /// (SHA-256 of those sectors in rising order), against `sha256`, the client's sum of the image's bytes there.
    /// The image's first sector is left out of its unit's `present` and has a FlashVerify of its own, the last one.
    /// Refused (busy) while anything stored is not programmed (FlashSync); (flash) when the sums differ - the probe
    /// has read again in the base mode first; (badRequest) for a unit no plan named, `present` beyond its plan's, or
    /// the first sector before every unit is verified.
    struct FlashVerify {
        using Reply = FlashVerified;
        std::uint32_t address{};
        std::uint16_t present{};
        Sha256Sum     sha256{};
        bool          operator==(FlashVerify const&) const = default;
    };

    /// The flashing ends: nothing new is started, a call that runs is let finish (`pending`: ask again). Then the
    /// probe resets the chip through its watchdog - the clocks and the flash interface as the boot ROM finds them -
    /// with core 0 halted at its reset vector (`halt`) or running; the target is every client's again. Every unit and
    /// the first sector verified, or nothing erased or programmed: the others are told flashEnd; else FlashEnded::fault
    /// says what failed (unverified where nothing else did) and the others are told flashFailed.
    struct FlashEnd {
        using Reply = FlashEnded;
        bool halt{};
        bool operator==(FlashEnd const&) const = default;
    };

    struct Settings {
        using Reply                            = SettingsState;
        bool operator==(Settings const&) const = default;
    };

    /// All of them stored, checked first: a field the probe does not take is refused (Failure::badSetting, `at` its
    /// SettingField) and nothing is stored. While a client flashes (FlashBegin) it waits like a request about the
    /// target: it changes the SWD clock the flashing runs at.
    struct SettingsWrite {
        using Reply = SettingsState;
        ProbeSettings settings{};
        bool          operator==(SettingsWrite const&) const = default;
    };

    /// The probe starts again, as after a power-up but for the target, which runs on. Every client's stream is told
    /// (ProbeRestart) and the target is let go as by a Detach; the answer comes before the probe goes, and then every
    /// connection ends. An image of the probe's own firmware that is on trial (uc_log/probe/Update.hpp) and was not
    /// kept yet is left by it. While a client flashes (FlashBegin) it waits like a request about the target: the
    /// target would be left in the chip's flash routines.
    struct Reboot {
        using Reply                          = Done;
        bool operator==(Reboot const&) const = default;
    };

    using Body = std::variant<Hello,
                              Attach,
                              Detach,
                              Access,
                              Halt,
                              Go,
                              CoreStatus,
                              ReadRegisters,
                              WriteRegister,
                              ClearBreakpoints,
                              Reset,
                              Transfer,
                              Sequence,
                              Status,
                              Health,
                              RttOpen,
                              RttWrite,
                              RttDrain,
                              RttClose,
                              Wait,
                              ProfileStart,
                              ProfileStop,
                              FlashBegin,
                              FlashPlan,
                              FlashData,
                              FlashSync,
                              FlashVerify,
                              FlashEnd,
                              Settings,
                              SettingsWrite,
                              Reboot>;

    using Reply = std::variant<Done,
                               Welcome,
                               Attached,
                               Accessed,
                               CoreState,
                               RegisterValues,
                               Transferred,
                               ProbeStatus,
                               ProbeHealth,
                               RttOpened,
                               RttWritten,
                               RttDrained,
                               RttClosed,
                               Waited,
                               ProfileStarted,
                               ProfileStopped,
                               FlashBegun,
                               FlashPlanned,
                               FlashStored,
                               FlashSynced,
                               FlashVerified,
                               FlashEnded,
                               SettingsState>;

    /// A request carries a tag and its body, its answer the tag back and the reply or the refusal.
    using Calls   = Rpc<Body, Reply, Refusal>;
    using Request = typename Calls::Request;
    using Answer  = typename Calls::Answer;

    // ---- the stream channel
    /// Client to probe, the stream channel's first message: whose stream this is.
    struct StreamOpen {
        std::uint16_t session{};   // Welcome's
        bool          operator==(StreamOpen const&) const = default;
    };

    /// Client to probe, any number of them behind the StreamOpen: the client has the pump's block at `position`
    /// (Block::position) and every block in front of it - the probe need not keep them for it any more. Only a
    /// client that asked for every byte has something to acknowledge; one that never does holds the pump back once
    /// the probe's stream is full of what it was handed.
    struct StreamAck {
        std::uint64_t position{};
        bool          operator==(StreamAck const&) const = default;
    };

    struct TargetEvent {
        TargetChange what{};
        bool         operator==(TargetEvent const&) const = default;
    };

    /// What another client did (never the receiver's own doing).
    struct SessionEvent {
        std::uint16_t       session{};
        SessionChange       what{};
        String<Limit::name> client{};
        bool                operator==(SessionEvent const&) const = default;
    };

    /// The stream's first block: the probe has read the StreamOpen, and what happens from here on is told.
    struct StreamOpened {
        std::uint16_t session{};
        bool          operator==(StreamOpened const&) const = default;
    };

    /// Bytes of up ring `ring`, in the order the target wrote them. `offset`: the bytes of this ring told before
    /// these since the pump's session opened (modulo 2^32) - a client sees by it that it missed none. A pass takes
    /// what a ring holds, as far as the probe has room and time for it, and tells it in blocks of at most
    /// Limit::rttData bytes: a block can end inside a record - the next block of the ring brings the rest.
    /// `more`: the pass knew of bytes of this ring behind this block - the ring's next block of the same pass, or
    /// bytes the pass left in the target's ring (its room, its time, the ring's share of it). A block that ends inside
    /// a record with `more` is cut by the probe and its rest is on the way; without it the pass read up to the write
    /// offset it saw, and a record that ends short there is the target's.
    struct RttData {
        std::uint8_t                      ring{};
        std::uint32_t                     epoch{};   // the RTT epoch of the pump's session
        std::uint32_t                     offset{};
        Vector<std::byte, Limit::rttData> data{};
        bool                              more{};
        bool                              operator==(RttData const&) const = default;
    };

    struct RttEvent {
        RttChange    what{};
        std::uint8_t ring{};   // offsetsOutOfRange
        std::uint32_t
          bytes{};   // lost: bytes of the ring; gap: bytes of blocks that went by; mark: its number
        bool operator==(RttEvent const&) const = default;
    };

    /// With RttChange::reinit, when the pass that saw the boot had written a read offset into the new boot's block
    /// (and put it back to 0): what could have been lost is nothing, unless the new boot logged a whole ring of
    /// `size` bytes inside `window`.
    struct RttLanded {
        std::uint8_t  ring{};
        std::uint32_t staleOffset{};   // the old boot's read offset that landed
        std::uint32_t writeOffset{};   // the new boot's write offset at the repair
        std::uint32_t size{};
        ProbeTime     window{};
        bool          operator==(RttLanded const&) const = default;
    };

    /// A session of the pump begins here in the stream: the bytes of the rings are counted from 0 behind it
    /// (RttData::offset). A client with a new place does not get the block of the session it joins - it begins
    /// behind RttOpened::told; one whose place was kept across the beginning does.
    struct RttSession {
        std::uint32_t number{};   // RttOpened::session
        std::uint32_t epoch{};    // the RTT epoch it began with
        bool          fenced{};   // false: no epoch fences it
        /// The words behind the epoch, read with it; nullopt: not fenced, or they could not be read.
        std::optional<BootWords> boots{};
        bool                     operator==(RttSession const&) const = default;
    };

    /// The target could not log as fast as it wanted because of the probe: the pump did not read for `length` in all,
    /// in `times` stretches since this was told last, the stream full of what a client had not taken yet - and the
    /// first pass behind them found up ring `ring` with less than a quarter of its `size` free (`waiting` bytes in it).
    /// What the target logged meanwhile and its ring had no room for is missing in the log, and its firmware may count
    /// it: the cause is the probe or the link to its client, not the firmware. It stands in front of what that pass
    /// read.
    struct RttHeld {
        ProbeTime     length{};
        std::uint32_t times{};
        std::uint8_t  ring{};
        std::uint32_t waiting{};
        std::uint32_t size{};
        bool          operator==(RttHeld const&) const = default;
    };

    /// Addresses a profile sampled on `core`, each with how often since the block that named it last: a client adds
    /// them up.
    struct ProfileCounts {
        std::uint32_t                         run{};
        std::uint8_t                          core{};
        Vector<PcCount, Limit::profileCounts> counts{};
        bool                                  operator==(ProfileCounts const&) const = default;
    };

    /// One burst of a profile in `samples` mode, in the order sampled: begun at the block's time, `took` long.
    /// 0xFFFFFFFF: a sample without an address.
    struct ProfileSamples {
        std::uint32_t                                run{};
        std::uint8_t                                 core{};
        Micros                                       took{};
        Vector<std::uint32_t, Limit::profileSamples> pcs{};
        bool operator==(ProfileSamples const&) const = default;
    };

    /// A profile's last block: what it sampled was told in front of it.
    struct ProfileEnded {
        std::uint32_t                       run{};
        ProfileEnd                          why{};
        ProbeTime                           lasted{};
        Vector<ProfileTotals, Limit::cores> cores{};   // one for each core sampled, lowest first
        bool                                operator==(ProfileEnded const&) const = default;
    };

    /// To every client, its own too: the probe starts again once the answers it owes are out - every connection
    /// ends then, and what the probe held for a client is gone. The target was let go and runs on. The pump reads
    /// no more from the restart's beginning, and a client that reads RTT is told this behind every block the pump
    /// had read for its place: what it has not received then, the probe never read - it stays in the target's
    /// rings for the next run. A connection that ends without it lost what the probe had read and not delivered.
    struct ProbeRestart {
        Restart       why{};
        std::uint16_t session{};   // Restart::asked: whose Reboot it is
        bool          operator==(ProbeRestart const&) const = default;
    };

    struct Block {
        ProbeTime at{};
        /// For a block of the RTT pump: where it stands in the pump's stream - what a client acknowledges it by
        /// (StreamAck) and names to go on behind it (RttResume). nullopt: a block of this stream alone (what a
        /// session did, the target's state, a gap).
        std::optional<std::uint64_t> position{};
        std::variant<TargetEvent,
                     SessionEvent,
                     StreamOpened,
                     RttData,
                     RttEvent,
                     RttLanded,
                     RttSession,
                     RttHeld,
                     ProfileCounts,
                     ProfileSamples,
                     ProfileEnded,
                     ProbeRestart>
             body{};
        bool operator==(Block const&) const = default;
    };

    /// Whether every Request, Answer and Block of this container family fits a frame. True for a probe's static
    /// containers, which a `static_assert(Wire<C>::fits)` there holds; a family without a worst case has none.
    static constexpr bool fits = [] {
        if constexpr(aglio::HasMaxSerializedSize<Request, std::uint32_t>
                     && aglio::HasMaxSerializedSize<Answer, std::uint32_t>
                     && aglio::HasMaxSerializedSize<Block, std::uint32_t>)
        {
            return aglio::maxSerializedSizeV<Request, std::uint32_t> <= Limit::frameBody
                && aglio::maxSerializedSizeV<Answer, std::uint32_t> <= Limit::frameBody
                && aglio::maxSerializedSizeV<Block, std::uint32_t> <= Limit::frameBody;
        } else {
            return false;
        }
    }();

    /// How these messages look on the wire as aglio writes them (aglio/shape.hpp): its encoding rules, every field's
    /// name and type - not the containers' capacities, not what an enumerator means.
    static constexpr std::uint64_t shape
      = aglio::shapeHashV<std::uint32_t, Request, Answer, StreamOpen, StreamAck, Block>;
};

/// The messages' shape, the same for every container family.
inline constexpr std::uint64_t wireShape{Wire<Detail::ShapeFamily>::shape};

// Pinned, so that every build of this file - a probe's on ARM, a printer's on x86-64, gcc or clang, libc++ or
// libstdc++ - holds the same shape or does not compile: two ends that both compile agree on it. A message, a field or
// an aglio encoding rule changed: put the new value here (and the probe needs an update).
static_assert(wireShape == 0x6D83'E255'8E49'1E1DULL,
              "the messages' wire shape is not the pinned one: another target's build would not "
              "read these bytes");

/// What both ends compare first: this file's text (the messages, the limits, the enumerators and what they mean) and
/// the messages' shape as the aglio both ends were built with writes them. A probe and a client that differ in either
/// do not talk: the client says so and offers to update the probe. There is no version and no older form of a message.
inline constexpr std::uint64_t schemaHash{Detail::mix(Detail::sourceHash(), wireShape)};

}   // namespace uc_log::probe
