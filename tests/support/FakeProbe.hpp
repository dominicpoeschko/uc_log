#pragma once

// A Kvasir debug probe for the host tests, in memory: what a client writes into its channel is answered at once, in
// the writing thread, as a probe answers (uc_log/probe/Wire.hpp) - no socket, no thread, and a read that finds nothing
// waits on the printer's clock (a test's virtual time). The target behind it is a few regions of memory, a core that
// halts and runs, its registers, DHCSR with the reset flag kept for each client, and counters of what was asked.
//
// Its RTT pump is the real probe's reading (uc_log/host_rtt/Rings.hpp) on that memory: a pass runs whenever a client
// reads its stream channel or asks something, and what it reads goes, block by block, into the place of every client
// - kept there until the client acknowledges it, also while the client is away (it closed RTT, its connection is
// gone), and sent again to the connection it comes back with. A new place begins where the real probe's begins: at
// the last point every ring stood at a record boundary (the session's beginning, or behind a pass that read every ring
// up to its write offset), with the blocks since handed to it too - as far as the last `historyBytes` of the
// session's blocks reach. A client whose connection goes while it has RTT open (not one that closed RTT first) is read
// for while it is away, as by the real probe: the pump runs on for its place (pumpOnce() is the probe's own loop then,
// nobody's request makes a pass). What the real probe's stream ring adds beyond that - a client that is passed, a pump
// that is held back, a place that is dropped after a while, the reading for one that is away ended by a full ring (its
// session kept: the stream the client finds is the same), a reset announced while the client is away - is not here:
// the probe firmware's own tests have them, and the real printer on a session the probe began. The
// session the probe begins by itself behind a boot is a test's call (beginForAway(), where the probe's loop would),
// and so is the end of the pause of a reset a client closed RTT for (pauseOver(): its connection gone and not back,
// it is read for from there). A place that was read for keeps the pump's session when its client closes it for good
// from another connection (RttClose::place) - without passes, until that client is back or the probe itself resets
// or flashes the target: the boot ends there, and so does a session nobody reads (keepsHeldAcrossReset: a probe
// that kept it, and let the client that came back join it). A reset drains the rings first, as the real probe's.
// restart() is the probe starting again: what it held is gone, and its Welcome carries another run (`runStart` is what it
// says of it: a test that wants a run behind a panic sets it).
//
// What the probe does by itself beside that: a wait looks at its value every `lookEvery` of the wait's own time, and
// its answer reaches the client when that time is over on the printer's clock (`changes`: what the firmware writes
// meanwhile); a profile samples the program counter a test wrote down (`pcs`) at `samplesPerMilli`, for as long as
// the printer's clock says, and tells its client's stream what it counted whenever the probe works.
//
// Its flash is a region of that memory, written as the probe's flashing engine writes it (Wire.hpp FlashBegin to
// FlashEnd; the probe firmware's core/Flasher.hpp): FlashPlans first, each compared by CRC-32 and given its erase kinds
// (a block or a half only over sectors of the image or erased ones, from blockFrom / halfFrom sectors that differ); the
// first FlashData ends the planning and makes the image's first sector wanted if anything is; sectors staged into
// FlashBegun::slots stages (busy beyond them); one call of the chip at a time, each taking the chip's time on the
// printer's clock - the unit holding the first sector erased first, a unit programmed once all its wanted sectors are
// staged, the next unit erased meanwhile, the flash flushed readable behind the last; FlashSync works on for
// flashSyncMost at most (its answer arrives that much later), FlashVerify sums the flash with SHA-256 (busy while
// anything stored is not programmed, flash where the sums differ), the first sector programmed only behind every unit
// verified, and FlashEnd pending while a call runs. The engine works whenever its client asks it anything - nothing
// runs between two requests but the time the next one finds. What a test makes it do wrong: a sector refused at a
// stage (flashRefusals), a chip that never ends a call (flashHangs), a FlashEnd pending more often (flashEndPending),
// a control channel that stops reading (stopReading()). While a client flashes, the target is its alone - the others'
// requests about it are refused (busy), they are told its begin and its end (flashEnd: every unit and the first sector
// verified; flashFailed: not) on their streams, the pump reads nothing, a running profile ends (ProfileEnd::stopped,
// behind the flashBegin that says why) - and a client that goes away in the middle has its flashing ended
// (flashFailed) and the target reset to run. The flashing client itself may ask nothing but its flash requests and
// what any client may (badRequest). Only a client that attached itself to core 0 may begin one; a FlashBegin refused
// after that (flashBeginFails, no flash) has told the others its begin and end and reset the target to run, as the
// probe firmware's Service does. The RAM the real probe's stages use is left as it is here.
//
// What a channel reads - the client's preamble, its requests, its StreamOpen and acknowledgements - goes through the
// probe's own session code (uc_log/probe/Session.hpp, ServerSession); what it answers and the faults a test sets are
// the fake's.
//
// One FakeProbe is one probe: every control() is a client's control channel (a session), stream() the stream channel
// a client opens after it. The members are the test's to set and read; while a reader thread uses a channel, under
// `mutex`.
#include "uc_log/detail/Lifetimebound.hpp"
#include "uc_log/host_rtt/Rings.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/HexImage.hpp"
#include "uc_log/printer/Profile.hpp"
#include "uc_log/probe/Client.hpp"
#include "uc_log/probe/HostWire.hpp"
#include "uc_log/probe/Session.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <boost/hash2/sha2.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <expected>
#include <functional>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mp-units/systems/si.h>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace uc_log_test_probe {
using namespace uc_log::probe;

class FakeProbe {
public:
    using W     = HostWire;
    using Clock = uc_log::printer::Clock;

    static constexpr std::uint32_t dhcsrAddress = 0xE000'EDF0;
    static constexpr std::uint32_t cpuidAddress = 0xE000'ED00;
    static constexpr std::uint32_t scsBase      = 0xE000'E000;

    std::mutex mutex;

    /// The target has its System Control Space (CPUID in it: what a host reads to see the target answer).
    FakeProbe() {
        addRegion(scsBase, 0x1000);
        setWord(cpuidAddress, cpuid);
    }

    // ---- what a test sets up
    std::uint64_t hash{schemaHash};   // the preamble's: another one is another schema
    bool          notAProbe{};        // the preamble's magic is something else
    bool          silent{};           // takes requests, answers none
    bool          gone{};             // every channel is closed
    bool          wrongTag{};         // answers carry another tag than their request
    bool          wrongReply{};       // answers every request with Done
    /// The next request that is not a Hello is refused with this.
    std::optional<Failure> refuseNext{};
    std::optional<Failure> attachFails{};
    /// The target's debug locked by this key: opened by it only, given by the Attach or held by the probe.
    std::optional<DebugKey> lockedBy{};
    /// The key the probe holds: the last one that opened the chip, entered at every Attach that brings none (as a
    /// probe's Service keeps it).
    std::optional<DebugKey> heldKey{};
    bool marksLost{};      // a drain's or a close's mark is answered and never told on the stream
    bool dropNextData{};   // the next block of ring bytes the pump reads goes by every client
    bool keepsNothing{};   // a client that names its place finds none kept
    bool losesAcks{};      // what clients acknowledge does not arrive
    /// A session the pump only keeps for a place away (nobody reads it) outlives the probe's own reset and flashing
    /// of the target, as a probe's did before it ended it there: the client that comes back joins the old boot's
    /// session, whose first pass meets the boot.
    bool keepsHeldAcrossReset{};
    /// The stream channel that is read next delivers this many bytes of what it has, and then every connection is
    /// cut: a block that was on its way arrives in part.
    std::optional<std::size_t> cutAfterBytes{};
    /// The pump's blocks from this position of its stream on wait in the probe, for every client (a link slower than
    /// the pump: what the probe read is still in its stream ring); nullopt: each goes out as it is told.
    std::optional<std::uint64_t> sendsBefore{};
    /// The room of the probe's stream ring for what a place keeps (its blocks not acknowledged): while a place holds
    /// this many bytes or more, the pump makes no pass by itself (the real probe's RttPump holds back the same way, and
    /// the target's ring fills - the firmware then counts what it cannot log). nullopt: a stream without bound.
    std::optional<std::size_t> streamRoom{};
    std::uint32_t              serial{0x00C0'FFEE};
    std::uint32_t              run{0x0000'0001};   // Welcome's; restart() changes it
    /// The probe's time and its last freeing of a stuck target, as a Welcome and a Status carry them (a test sets
    /// them: the fake frees nothing itself).
    ProbeTime              uptime{};
    std::optional<Freeing> freed{};
    /// Why this run of the probe began, and what Health answers (its time and its loops' turns go on by themselves).
    W::RunStart              runStart{.by       = StartedBy::software,
                                      .before   = RunEnded::planned,
                                      .failures = 0,
                                      .core     = 0,
                                      .pc       = 0,
                                      .code     = 0,
                                      .part     = {},
                                      .lasted   = {}};
    W::ProbeHealth           health{};
    std::uint32_t            slowerSteps{};   // Counters::slowerSteps of a Status
    std::optional<KiloHertz> slowedTo{};   // SWCLK in a Status: slower than the attach said it is
    /// The probe's reset line reaches the target; else its pulse is refused (Failure::noReset).
    bool lineWired{true};
    /// Called behind every Reset a client asks for, under the probe's mutex: what the reset does to the target's RAM
    /// (a test's choice).
    std::function<void(W::Reset const&)> onReset{};
    /// Called in front of every RttOpen that is served, under the probe's mutex: what happens to the target between
    /// what its client did before and the open (a test's choice).
    std::function<void()> onRttOpen{};
    /// Called behind the drain of every RttClose of a session's own RTT, under the probe's mutex: what the target
    /// does while its client drains and closes (a test's choice).
    std::function<void(W::RttClose const&)> onRttClose{};
    /// Called in front of every read of a client's stream channel, under the probe's mutex: what the target logs while
    /// its client reads (a test's choice: a link that always has something more for a read that waits a moment).
    std::function<void()> onStreamRead{};
    /// Called with every acknowledgement that arrives, under the probe's mutex: what its client has done by then.
    std::function<void(std::uint64_t)> onAcknowledge{};
    /// Passes the pump makes each time the probe works (a channel is read or written); 0: only pumpOnce() makes
    /// them, and a ring that holds more than a pass reads stays read in part.
    unsigned passesAWork{16};
    /// Bytes of a ring a pass takes at most: a probe whose pass is cut short (by its time, by its stream's room) -
    /// the block ends wherever that falls, inside a record too, and says that more is to come.
    std::size_t passMost{Limit::rttData};
    /// Passes a drain makes at most (RttDrain, RttClose, a session's end); 0: none - a target that logs faster than
    /// a drain reads, whose rings a close leaves inside a record.
    unsigned drainPasses{64};
    /// What a new place is told of where it begins, in place of the pump's own word (a test's choice: a probe that
    /// cannot catch up with the target).
    std::optional<PlaceStart> startTold{};
    std::string               build{"fake build"};
    std::uint32_t             dpidr{0x4C01'3477};
    std::uint32_t             cpuid{0x411F'D210};
    KiloHertz                 fastest{50'000 * mp_units::si::kilo<mp_units::si::hertz>};

    // ---- the target
    std::map<std::uint32_t, std::vector<std::byte>> regions{};   // by base address
    std::array<std::uint32_t, Limit::registers>     registers{};
    bool                                            attached{};
    bool                                            halted{};
    bool                                            sleeping{};
    bool                                            lockedUp{};
    bool
      heldInReset{};   // S_RESET_ST at every look, once they have shown it for resetLasts (Wire.hpp, Access)
    static constexpr std::chrono::milliseconds resetLasts{300};
    bool                                       haltOnReset{};   // what the last Reset asked
    // Where a reset leaves the core's PC (DCRSR.REGSEL 15) and MSP (17), and where a flashing leaves its PC: the
    // fake's own numbers, no chip's - what a reset or the chip's flash routines do to the registers set up before.
    static constexpr std::uint32_t resetPc{0x0000'7A00};
    static constexpr std::uint32_t resetSp{0x2004'0000};
    static constexpr std::uint32_t flashRoutinesPc{0x0000'7B00};

    // ---- a profile: what a core's sampled program counter reads, sample after sample (the list goes round; none:
    // every sample is without an address), and how many samples a millisecond of the printer's clock brings
    std::array<std::vector<std::uint32_t>, Limit::cores> pcs{};
    std::uint32_t                                        samplesPerMilli{100};
    /// A profile whose time is over, or that was stopped, does not tell its end while this is set - a probe whose
    /// stream has no room for it yet: it stays busy with that profile.
    bool profileEndHeld{};
    /// What the probe sampled and told, by core and address as the wire carries it.
    std::map<std::pair<std::uint8_t, std::uint32_t>, std::uint64_t> profiled{};

    // ---- a wait: what the firmware writes while waits look at their values - the word at `address` becomes `value`
    // once the waits of this probe have looked for `after`, all of them together
    struct Change {
        std::chrono::microseconds after{};
        std::uint32_t             address{};
        std::uint32_t             value{};
    };

    std::vector<Change> changes{};
    /// The value of a wait is looked at this often.
    static constexpr std::chrono::microseconds lookEvery{100};

    // ---- the flash: addFlash() makes it
    std::uint32_t flashBase{};
    std::uint32_t flashSize{};   // 0: no flash the probe knows (FlashBegin: unsupported)
    std::uint32_t flashSector{};
    std::uint32_t flashBlock{};   // a unit (FlashBegun::block)
    /// What FlashBegun says besides the layout.
    std::uint8_t                flashSlots{4};
    Millis                      flashPatience{7500};
    FlashSizeFrom               flashSizeFrom{FlashSizeFrom::row};
    std::array<std::uint8_t, 3> flashJedec{0xEF, 0x40, 0x16};
    Hertz                       flashClkSys{86'800'000 * mp_units::si::hertz};
    /// The chip's times: the W25Q32JV's typical ones (its datasheet, AC Electrical Characteristics: tSE 45 ms, tBE1
    /// 120 ms, tBE2 150 ms, tPP 0.4 ms a 256-byte page - 6.4 ms a sector), and a flush.
    std::chrono::microseconds eraseSectorTime{45'000};
    std::chrono::microseconds eraseHalfTime{120'000};
    std::chrono::microseconds eraseBlockTime{150'000};
    std::chrono::microseconds programSectorTime{6'400};
    std::chrono::microseconds flushTime{200};
    /// The larger erases from this many sectors that differ of a unit's 16, of a half's 8 (the probe's cost rule).
    unsigned blockFrom{6};
    unsigned halfFrom{5};
    /// The control channels stop reading when the FlashData of this sector comes (stopReading()).
    std::optional<std::uint32_t> stopReadingAt{};
    /// A call of the chip that never ends.
    bool flashHangs{};
    /// FlashEnd answers `pending` this many times more than its call makes it.
    unsigned flashEndPending{};
    /// The next FlashEnd's answer carries this fault (a fault the probe found that no answer before told).
    std::optional<FlashFault> flashEndFault{};
    /// The next FlashPlan's answer wants these sectors too (whether the unit has them or not; once).
    std::uint16_t flashPlanWantsMore{};
    /// The sector at this address is taken as equal by every plan of its unit in the planning whatever the flash
    /// holds (a CRC-32 that collides, for good): the unit's FlashVerify finds it, and the plan of the unit again
    /// writes it whole.
    std::optional<std::uint32_t> flashCrcCollides{};
    /// FlashVerify refused busy this many times more than what is pending makes it.
    unsigned flashVerifyBusyMore{};

    /// The sector at `sector` refused at `stage` this many times: plan - its unit's FlashPlan refused (`why`);
    /// staged - its FlashData answered corrupt; erase - left as it was by the erase; program - programmed with its
    /// first byte wrong; verify - its unit's FlashVerify refused (flash) whatever the flash holds.
    struct FlashRefusal {
        std::uint32_t sector{};
        FlashStage    stage{};
        unsigned      times{1};
        Failure       why{Failure::timeout};
    };

    std::vector<FlashRefusal> flashRefusals{};
    /// The next FlashBegins are refused flashBusy this often (the flash part busy with what it was given before).
    unsigned flashBeginBusy{};
    /// The next FlashBegin is refused with this, once the target was taken (the others told its begin and end, the
    /// target reset to run).
    std::optional<Failure> flashBeginFails{};
    /// How much later than their request the answers of the flash requests arrive: a probe that works on a target up
    /// to its deadline and beyond.
    std::chrono::milliseconds flashAnswersTake{};
    /// When the FlashData of the sector at this address arrives, every connection is cut (once): the answer never
    /// comes.
    std::optional<std::uint32_t> cutAtFlashData{};
    /// When the FlashData of the sector at this address arrives, a reset by the line (another client's, or its own
    /// from another connection) has ended the flashing just before (once): the probe has none any more, and refuses
    /// it and the FlashEnd behind it as it refuses them without a FlashBegin (Service.hpp endFlashingForLine).
    std::optional<std::uint32_t> lineEndsFlashingAt{};
    /// The client that flashes is done after the others' requests were refused this many times: its FlashEnd and the
    /// reset it makes next, and the next request finds the target free (once).
    std::optional<unsigned> othersFlashingEndsAfter{};
    /// That client's reset halts the core at its vector (as a printer's flash does), not lets it run.
    bool othersFlashingResetHalts{};

    /// The session `session` (its Welcome's number) begins a flashing, as its FlashBegin would, when `after` more
    /// requests of any session have been answered (once): another client's flashing in the middle of this one's work.
    struct OthersFlashBegin {
        unsigned      after{};
        std::uint16_t session{};
    };

    std::optional<OthersFlashBegin> othersFlashBegins{};

    // ---- what was asked
    std::vector<std::string> clients{};   // every Hello's name
    W::Attach                lastAttach{};
    W::Reset                 lastReset{};
    W::RttOpen               lastRttOpen{};     // whatever its answer
    W::RttOpened             lastRttOpened{};   // the last answer that opened RTT
    std::vector<WriteWord>   wordWrites{};   // every writeWord, in order (also those into a region)
    std::vector<W::Transfer> transfers{};
    std::vector<W::Sequence> sequences{};
    unsigned                 requests{};
    std::map<std::size_t, unsigned> requestsByKind{};   // by W::Body's variant index
    unsigned                        attaches{};         // Attach requests, whatever their answer
    unsigned                        accesses{};
    unsigned                        resets{};
    unsigned                        breakpointClears{};
    unsigned                        detaches{};
    unsigned                        statusRequests{};
    unsigned                        healthRequests{};
    unsigned rttOpens{};     // RttOpen requests that were answered with a session
    unsigned rttResumes{};   // of them: answered with the place the client named
    unsigned acknowledgements{};
    unsigned rttDrains{};
    unsigned rttCloses{};   // RttClose requests of a client that had RTT open
    std::optional<W::RttClose>
             lastRttClose{};   // the last of them, or of a place closed from another connection
    unsigned placeCloses{};    // RttClose::place requests that found the place (its reading ended)
    unsigned placeClosesAtReset{};     // placeCloses when the last Reset came
    std::uint64_t        rttBytes{};   // ring bytes the pump has told
    std::vector<W::Wait> waits{};      // every Wait, in order
    W::ProfileStart      lastProfileStart{};
    unsigned             profileStarts{};   // ProfileStart requests that began a profile
    unsigned             profileStops{};    // ProfileStop requests, whatever their answer
    /// A flash request as it came: its kind and its address (FlashPlan, FlashData, FlashVerify).
    enum class FlashAsk : std::uint8_t { begin, plan, data, sync, verify, end };

    struct FlashAsked {
        FlashAsk      what{};
        std::uint32_t address{};
        std::size_t
          unread{};   // answers of the client's earlier requests it had not read whole then
    };

    std::vector<FlashAsked>   flashAsked{};    // every flash request of a flashing client, in order
    std::vector<W::FlashData> flashWrites{};   // every FlashData, in order, whatever its answer
    std::vector<W::FlashPlan> flashPlans{};    // every FlashPlan, in order
    std::vector<W::FlashVerify> flashVerifies{};       // every FlashVerify, in order
    std::vector<std::uint32_t>  flashProgramOrder{};   // sectors as their program calls ended
    unsigned                    flashBegins{};         // FlashBegin requests that began a flashing
    unsigned                    flashEnds{};           // FlashEnd requests that ended one
    unsigned                    flashEndsPending{};    // FlashEnd requests answered pending
    unsigned                    flashSyncs{};
    unsigned                    flashStored{};       // FlashData answered with FlashStored
    unsigned                    flashCorrupts{};     // FlashData answered corrupt
    unsigned                    flashNoStage{};      // FlashData refused busy: every stage taken
    unsigned                    flashVerifyBusy{};   // FlashVerify refused busy
    unsigned                    flashProgrammed{};   // sectors programmed
    unsigned                    flashStagesMost{};   // stages taken at once, at most
    /// Answers of this client's earlier requests it had not read when a FlashData came, at most: how far ahead of
    /// the answers it sends.
    std::size_t                  flashAheadMost{};
    std::optional<W::FlashEnded> lastFlashEnded{};
    std::optional<W::FlashEnd>   lastFlashEnd{};   // the last FlashEnd asked
    unsigned flashAbandoned{};   // flashings ended by the probe: their client went away
    unsigned busyRefusals{};     // requests refused because another client flashed
    unsigned goes{};             // Go requests answered
    // Reboot requests: each told every stream, the target let go; the start behind it is the test's (restart())
    unsigned reboots{};
    /// What Settings answers. A SettingsWrite stores what it is given (an empty hostname is refused as a probe
    /// refuses it), and its SWD clock runs at once; the rest runs after a restart the fake does not make.
    W::SettingsState settings{};

    void addRegion(std::uint32_t base,
                   std::size_t   size) {
        regions[base].assign(size, std::byte{});
    }

    /// A flash of `size` bytes at `base`, in sectors of `sector` bytes, erased.
    void addFlash(std::uint32_t base,
                  std::uint32_t size,
                  std::uint32_t sector) {
        regions[base].assign(size, std::byte{0xFF});
        flashBase   = base;
        flashSize   = size;
        flashSector = sector;
        flashBlock  = sector * static_cast<std::uint32_t>(Limit::unitSectors);
    }

    /// Whether a client flashes now.
    [[nodiscard]] bool flashing() const { return flashing_.has_value(); }

    /// The control channels take nothing more: a write waits for its deadline and fails there.
    void stopReading() { readsNothing_ = true; }

    [[nodiscard]] std::uint32_t word(std::uint32_t address) const {
        std::uint32_t v{};
        for(std::uint32_t i = 0; i != 4; ++i) {
            v |= std::to_integer<std::uint32_t>(*byteAt(address + i)) << (8U * i);
        }
        return v;
    }

    void setWord(std::uint32_t address,
                 std::uint32_t value) {
        for(std::uint32_t i = 0; i != 4; ++i) {
            *byteAt(address + i) = static_cast<std::byte>(value >> (8U * i));
        }
    }

    /// The core was reset, by whomever: every client sees S_RESET_ST once, and hears of it on its stream.
    void coreReset() {
        for(auto& s : sessions_) { s.resetPending = true; }
        halted        = haltOnReset;
        registers[15] = resetPc;
        registers[17] = resetSp;
        tell(W::TargetEvent{.what = TargetChange::resetSeen});
    }

    /// A block to every open stream.
    template<typename Event>
    void tell(Event const& event) {
        std::vector<std::byte> frame;
        Frame::append(frame,
                      W::Block{.at = ProbeTime{++time_}, .position = std::nullopt, .body = event});
        for(auto& s : streams_) {
            if(s->open) { s->out.insert(s->out.end(), frame.begin(), frame.end()); }
        }
    }

    /// A client's control channel: a new session.
    std::unique_ptr<Channel> control() {
        std::scoped_lock<std::mutex> const lock{mutex};
        sessions_.push_back(Session{.id = static_cast<std::uint16_t>(sessions_.size() + 1)});
        return std::make_unique<Control>(*this, sessions_.size() - 1);
    }

    /// A stream channel; it belongs to the session its StreamOpen names.
    std::unique_ptr<Channel> stream() {
        std::scoped_lock<std::mutex> const lock{mutex};
        streams_.push_back(std::make_shared<StreamState>());
        return std::make_unique<Stream>(*this, streams_.back());
    }

    [[nodiscard]] std::size_t sessionCount() const { return sessions_.size(); }

    /// Whether the pump reads the target's rings now.
    [[nodiscard]] bool pumping() const { return pump_.has_value(); }

    /// Whether a profile runs, or has its end still to tell.
    [[nodiscard]] bool profiling() const { return profiling_.has_value(); }

    /// Clients that have RTT open.
    [[nodiscard]] std::size_t rttClients() const {
        return static_cast<std::size_t>(std::ranges::count(sessions_, true, &Session::rtt));
    }

    /// Blocks the probe keeps for clients that have not acknowledged them.
    [[nodiscard]] std::size_t blocksKept() const {
        std::size_t kept{};
        for(auto const& place : places_) { kept += place.blocks.size(); }
        return kept;
    }

    /// The pump has this to say of the target.
    void pumpTells(RttChange what) {
        tellRtt(W::RttEvent{.what = what, .ring = 0, .bytes = 0});
        flush();
    }

    /// The pump was held back by its stream, and says so in front of what it reads next.
    void pumpWasHeld(W::RttHeld const& held) {
        tellRtt(held);
        flush();
    }

    /// A printer acknowledged every block kept so far, and went.
    void forgetKept() {
        for(auto& place : places_) { place.blocks.clear(); }
    }

    /// Where the pump's next block goes in its stream.
    [[nodiscard]] std::uint64_t streamPosition() const { return position_; }

    /// The blocks sendsBefore held back go out (and every block from now on).
    void sendHeld() {
        sendsBefore.reset();
        flush();
    }

    /// One pass of the pump, as the probe makes them by itself (a case that sets passesAWork to 0 makes them here);
    /// whether it did anything.
    bool pumpOnce() { return pumpPass(uc_log::host_rtt::Cap::halfWhenShared); }

    /// What a probe does by itself when a boot ended the pump's session while a place is
    /// read for - the next one begun on the same block, once the boot set it up. Called where the probe's loop would
    /// (a test under the mutex). True: it began.
    bool beginForAway() {
        if(pump_ || std::ranges::none_of(places_, &Place::reading)) { return false; }
        bool const began = !beginSession(pumpOpened_);
        flush();
        return began;
    }

    /// Whether a place that asked for every byte is away and not closed for good: the real probe keeps it against a
    /// reader it holds back for resumeGrace (Service::expire).
    bool keepsAPlaceAway() {
        return std::ranges::any_of(places_, [](Place const& place) {
            return place.token != 0 && place.away && !place.closedForGood;
        });
    }

    /// The pause of a reset is over for the clients that closed RTT for it (RttClose::resetPause), whose connections
    /// went and that are not back on their places: read for from now, as by the probe's own loop (its
    /// readAfterPause; beginForAway() is the session it then begins). True: one is.
    bool pauseOver() {
        bool any{};
        for(auto& place : places_) {
            if(!std::exchange(place.readAfter, false)) { continue; }
            place.reading = true;
            place.readFor = true;
            any           = true;
        }
        return any;
    }

    /// A restart the probe was asked for, as Wire.hpp's ProbeRestart says it goes: the pump's passes read what the
    /// rings hold now and every block read for a place goes to its stream, the ProbeRestart behind them; each
    /// connection ends once its stream is read that far. restart() is the new run that follows.
    void leave(Restart why) {
        work();
        tell(W::ProbeRestart{.why = why, .session = 0});
        cutAfterBytes = std::numeric_limits<std::size_t>::max();
    }

    /// The probe starts again: every connection is cut, and what it held for its clients - their places, the
    /// pump's session, what was read and not delivered - is gone. Its Welcome carries another run; the target and
    /// its rings are as they were.
    void restart() {
        cut();
        places_.clear();
        pump_.reset();
        join_.reset();
        history_.clear();
        historyHeld_ = 0;
        boundary_.reset();
        pumpSession_ = 0;
        position_    = 0;
        marks_       = 0;
        tokens_      = 0;
        heldKey.reset();
        ++run;
    }

    /// Every connection is cut, as a network that fails cuts them: what was on its way is gone, the clients find
    /// their channels dead; new connections are taken.
    void cut() {
        for(std::size_t i = 0; i != sessions_.size(); ++i) {
            if(!sessions_[i].dead) {
                sessions_[i].dead = true;
                closed(i);
            }
        }
        for(auto& s : streams_) {
            s->dead = true;
            s->open = false;
            s->out.clear();
        }
    }

private:
    using Rings = uc_log::host_rtt::Rings<Limit::rttRings>;

    struct Session {
        std::uint16_t id{};
        std::string   name{};   // its Hello's
        bool          hello{};
        bool          attached{};   // its own Attach answered, no Detach since
        std::uint8_t  core{};       // its Attach's
        bool          resetPending{};
        bool          rtt{};    // takes the pump's blocks
        bool          dead{};   // its connection was cut
    };

    // A client's place in the pump's stream: the blocks it has not acknowledged, how many of them are on their way,
    // and whether its client is there.
    struct Place {
        std::uint64_t token{};     // 0: its client did not ask for every byte
        std::uint16_t session{};   // the session that reads it; 0: its client is gone
        bool          away{};      // its client closed RTT, or is gone
        bool again{};   // its connection is gone: what was sent and not acknowledged is sent again
        bool reading{};   // its connection went with RTT open: the pump reads on for it
        // it was read for while away (also once that reading ended): the pump's session is kept for it
        bool readFor{};
        bool
          pausedFor{};   // its client closed RTT for a reset the firmware announced (RttClose::resetPause)
        bool
          readAfter{};   // ... and its connection went since: read for once the pause is over (pauseOver())
        // its client closed it for good from another connection (RttClose::place), and nobody took it back since:
        // the probe drops it at once where it holds a reader back (Service::expire) - a place away and not closed
        // for good holds the stream ring for resumeGrace
        bool closedForGood{};
        // closed: blocks from this position on are kept, not sent
        std::optional<std::uint64_t>                                 until{};
        std::deque<std::pair<std::uint64_t, std::vector<std::byte>>> blocks{};   // position, frame
        std::size_t sent{};   // of them: on their way
    };

    // the pump's surroundings: the target's memory, the printer's clock
    struct Environment {
        FakeProbe& probe;
        bool       failed{};

        bool read(std::uint32_t        address,
                  std::span<std::byte> out) {
            for(std::size_t i = 0; i != out.size(); ++i) {
                auto const* const b = probe.byteAt(address + static_cast<std::uint32_t>(i));
                if(b == nullptr) {
                    failed = true;
                    return false;
                }
                out[i] = *b;
            }
            return true;
        }

        bool write(std::uint32_t              address,
                   std::span<std::byte const> data) {
            for(std::size_t i = 0; i != data.size(); ++i) {
                auto* const b = probe.byteAt(address + static_cast<std::uint32_t>(i));
                if(b == nullptr) {
                    failed = true;
                    return false;
                }
                *b = data[i];
            }
            return true;
        }

        bool writeWord(std::uint32_t address,
                       std::uint32_t value) {
            if(probe.byteAt(address) == nullptr || probe.byteAt(address + 3) == nullptr) {
                failed = true;
                return false;
            }
            probe.setWord(address, value);
            return true;
        }

        std::chrono::microseconds now() {
            return std::chrono::duration_cast<std::chrono::microseconds>(
                     Clock::now().time_since_epoch())
                 + waited;
        }

        // no sleep under the probe's mutex: an epoch that is odd now is odd for this open
        void wait(std::chrono::microseconds time) { waited += time; }

        std::chrono::microseconds waited{};
    };

    using Server = ServerSession<W>;
    using Inbox  = Frame::Inbox<std::vector<std::byte>>;

    struct StreamState {
        std::deque<std::byte> out{};
        Inbox                 in{};
        Server::Stream        served{};   // what the client said on it
        bool                  open{};
        bool                  dead{};   // its connection was cut
        std::uint16_t         session{};
    };

    /// A block of the pump: into every place, at its position in the pump's stream, and on its way to the clients
    /// that are there. `goesBy`: no place gets it (its position is taken all the same).
    template<typename Event>
    void tellRtt(Event const& event,
                 bool         goesBy = false) {
        std::vector<std::byte> frame;
        Frame::append(frame,
                      W::Block{.at = ProbeTime{++time_}, .position = position_, .body = event});
        if(!goesBy) {
            for(auto& place : places_) { place.blocks.emplace_back(position_, frame); }
            historyHeld_ += frame.size();
            history_.emplace_back(position_, frame);
            while(historyHeld_ > historyBytes) {
                historyHeld_ -= history_.front().second.size();
                history_.pop_front();
            }
        }
        position_ += frame.size();
        flush();
    }

    // Where a client that joins can begin, as the real probe's RttPump::JoinPoint.
    struct Join {
        std::uint64_t                              position{};
        std::array<std::uint32_t, Limit::rttRings> told{};
        bool                                       whole{};
    };

    [[nodiscard]] bool holds(Join const& join) const {
        return join.position == position_
            || (!history_.empty() && history_.front().first <= join.position);
    }

    // The last join point, if the history still has its blocks.
    [[nodiscard]] std::optional<Join> held() const {
        if(!pump_ || !join_ || !holds(*join_)) { return std::nullopt; }
        return join_;
    }

    // Where a new place begins, as the real probe's Service::joinPoint: the session's beginning for the client that
    // began it, else the last point every ring stood at a record boundary - read up to their write offsets now if
    // there is none. nullopt: the stream's head, or the reading up met the session's end (no pump any more).
    std::optional<Join> joinPoint(bool begins) {
        auto found = held();
        if(begins || (found && found->whole)) { return found; }
        static_cast<void>(drainRings());
        if(!pump_) { return std::nullopt; }
        if(auto const caught = held(); caught && caught->whole) { return caught; }
        return found;
    }

    // What the places hold for clients that are there, as far as each may be sent, into their stream channels.
    void flush() {
        for(auto& place : places_) {
            if(place.session == 0) { continue; }
            auto const stream = std::ranges::find_if(streams_, [&](auto const& s) {
                return s->open && s->session == place.session;
            });
            if(stream == streams_.end()) { continue; }
            // (a place that was closed is sent what stood in front of its close)
            auto const limit
              = std::min(place.until.value_or(position_), sendsBefore.value_or(position_));
            while(place.sent != place.blocks.size() && place.blocks[place.sent].first < limit) {
                auto const& frame = place.blocks[place.sent].second;
                (*stream)->out.insert((*stream)->out.end(), frame.begin(), frame.end());
                ++place.sent;
            }
        }
    }

    // The client of `session` has the pump's block at `position`, and every one in front of it.
    void acknowledge(std::uint16_t session,
                     std::uint64_t position) {
        if(losesAcks) { return; }
        ++acknowledgements;
        if(onAcknowledge) { onAcknowledge(position); }
        for(auto& place : places_) {
            if(place.session != session) { continue; }
            while(place.sent != 0 && place.blocks.front().first <= position) {
                place.blocks.pop_front();
                --place.sent;
            }
        }
    }

    [[nodiscard]] Place* placeOf(Session const& session) {
        auto const place = std::ranges::find(places_, session.id, &Place::session);
        return place == places_.end() ? nullptr : &*place;
    }

    // One pass of the pump, as the probe's own (the probe firmware's RttPump): true - it read or told something.
    bool pumpPass(uc_log::host_rtt::Cap cap) {
        if(!pump_ || flashing_) { return false; }
        auto&                                                              pump = *pump_;
        Environment                                                        environment{*this};
        auto const                                                         rings = pump.up().size();
        std::array<std::array<std::byte, Limit::rttData>, Limit::rttRings> chunks{};
        std::array<std::span<std::byte>, Limit::rttRings>                  outs{};
        for(std::size_t i = 0; i != rings; ++i) {
            outs[i] = std::span{chunks[i]}.first(std::min<std::size_t>(passMost, Limit::rttData));
        }
        std::array<std::uint32_t, Limit::rttRings> taken{};
        auto const result = pump.readAll(environment, std::span{outs}.first(rings), taken, cap);
        bool       did{};
        for(std::size_t i = 0; i != rings; ++i) {
            if(taken[i] == 0) { continue; }
            W::RttData data{.ring   = static_cast<std::uint8_t>(i),
                            .epoch  = pump.sessionEpoch(),
                            .offset = told_[i],
                            .data   = {},
                            .more   = pump.left()[i] != 0};
            auto const bytes = std::span{chunks[i]}.first(taken[i]);
            data.data.assign(bytes.begin(), bytes.end());
            tellRtt(data, std::exchange(dropNextData, false));
            told_[i] += taken[i];
            rttBytes += taken[i];
            did = true;
        }
        using uc_log::host_rtt::PassEnd;
        if(result.end != PassEnd::failed || result.unsaved != 0) {
            boundary_ = result.end == PassEnd::done && pump.caughtUp();
        }
        if(boundary_.value_or(false)) {
            join_ = Join{.position = position_, .told = told_, .whole = true};
        }
        switch(result.end) {
        case PassEnd::done:
            if(pump.state().there != blockThere_) {
                blockThere_ = pump.state().there;
                tellRtt(
                  W::RttEvent{.what  = blockThere_ ? RttChange::blockBack : RttChange::blockGone,
                              .ring  = 0,
                              .bytes = 0});
                did = true;
            }
            break;
        case PassEnd::reinit:
            if(auto const landed = pump.landed()) {
                tellRtt(
                  W::RttLanded{.ring        = static_cast<std::uint8_t>(landed->ring),
                               .staleOffset = landed->staleOffset,
                               .writeOffset = landed->writeOffset,
                               .size        = landed->size,
                               .window = std::chrono::duration_cast<ProbeTime>(landed->window)});
            }
            pump_.reset();
            join_.reset();
            tellRtt(W::RttEvent{.what = RttChange::reinit, .ring = 0, .bytes = 0});
            boundary_ = true;
            did       = true;
            break;
        case PassEnd::offsetsOutOfRange:
            pump_.reset();
            join_.reset();
            tellRtt(W::RttEvent{.what  = RttChange::offsetsOutOfRange,
                                .ring  = static_cast<std::uint8_t>(result.ring),
                                .bytes = 0});
            did = true;
            break;
        case PassEnd::reset:   // (an environment without a ResetWitness sees none)
        case PassEnd::failed:
            if(result.unsaved != 0) {
                tellRtt(W::RttEvent{.what = RttChange::lost, .ring = 0, .bytes = result.unsaved});
                did = true;
            }
            break;
        case PassEnd::failedAfterData: break;
        }
        return did;
    }

    // A profile that runs, as the probe's own (the probe firmware's Profiler): what it has sampled and told.
    struct Profiling {
        std::uint16_t                           session{};
        std::uint32_t                           run{};
        std::uint8_t                            cores{};
        Clock::time_point                       began{};
        std::optional<Clock::time_point>        until{};   // nullopt: until it is stopped
        bool                                    stopped{};
        std::array<std::uint64_t, Limit::cores> samples{};
        std::array<std::uint64_t, Limit::cores> none{};
    };

    // A block for one client's stream alone.
    template<typename Event>
    void tellStream(StreamState& stream,
                    Event const& event) {
        std::vector<std::byte> frame;
        Frame::append(frame,
                      W::Block{.at = ProbeTime{++time_}, .position = std::nullopt, .body = event});
        stream.out.insert(stream.out.end(), frame.begin(), frame.end());
    }

    // What the profile sampled since the probe last worked, as counts onto its client's stream; behind its time,
    // or its stop, its end. `endNow`: it ends here, whatever its time and profileEndHeld say.
    void profileWork(bool endNow = false) {
        if(!profiling_) { return; }
        auto&      p      = *profiling_;
        auto const stream = std::ranges::find_if(streams_, [&](auto const& s) {
            return s->open && s->session == p.session;
        });
        if(stream == streams_.end()) { return; }
        auto const now   = Clock::now();
        auto const upTo  = p.until ? std::min(now, *p.until) : now;
        auto const micro = std::chrono::duration_cast<std::chrono::microseconds>(upTo - p.began);
        auto const due   = static_cast<std::uint64_t>(micro.count()) * samplesPerMilli / 1000U;
        for(std::uint8_t core = 0; core != Limit::cores; ++core) {
            if((p.cores & (1U << core)) == 0) { continue; }
            std::map<std::uint32_t, std::uint32_t> fresh;
            for(; p.samples[core] < due; ++p.samples[core]) {
                auto const& list = pcs[core];
                auto const  pc   = list.empty()
                                   ? uc_log::printer::profileNoAddress
                                   : list[static_cast<std::size_t>(p.samples[core] % list.size())];
                if(pc == uc_log::printer::profileNoAddress) {
                    ++p.none[core];
                } else {
                    ++fresh[pc];
                    ++profiled[{core, pc}];
                }
            }
            W::ProfileCounts block{.run = p.run, .core = core, .counts = {}};
            for(auto const& [pc, count] : fresh) {
                block.counts.push_back(PcCount{.pc = pc, .count = count});
                if(block.counts.size() == Limit::profileCounts) {
                    tellStream(**stream, block);
                    block.counts.clear();
                }
            }
            if(!block.counts.empty()) { tellStream(**stream, block); }
        }
        if(!endNow && (!p.until || now < *p.until || profileEndHeld)) { return; }
        W::ProfileEnded ended{.run    = p.run,
                              .why    = p.stopped ? ProfileEnd::stopped : ProfileEnd::timeUp,
                              .lasted = std::chrono::duration_cast<ProbeTime>(micro),
                              .cores  = {}};
        for(std::uint8_t core = 0; core != Limit::cores; ++core) {
            if((p.cores & (1U << core)) == 0) { continue; }
            ended.cores.push_back(ProfileTotals{.core      = core,
                                                .samples   = p.samples[core],
                                                .none      = p.none[core],
                                                .uncounted = 0,
                                                .failed    = 0});
        }
        tellStream(**stream, ended);
        profiling_.reset();
    }

    // What the probe does unasked, between its channels' events.
    void work() {
        // (a session only kept for a place away has no passes: nobody reads it)
        for(unsigned pass = 0; pass != passesAWork && sessionRead() && streamHasRoom()
                               && pumpPass(uc_log::host_rtt::Cap::halfWhenShared);
            ++pass)
        {}
        flush();
        profileWork();
    }

    // The pump's next session on the block `which` names (its lossless false, no resume), as the real probe's
    // RttPump::start: where it begins is a record boundary only where the read offsets are known to stand at one.
    std::optional<Refusal> beginSession(W::RttOpen const& which) {
        Environment environment{*this};
        pump_ = Rings::open(environment,
                            which.block,
                            which.buffers,
                            which.epoch == 0 ? std::nullopt : std::optional{which.epoch});
        if(!pump_) {
            return Refusal{.why = environment.failed ? Failure::accessFault : Failure::noRttBlock};
        }
        pumpOpened_ = which;
        told_.fill(0);
        blockThere_ = true;
        ++pumpSession_;
        // told to the places that are kept; a new place begins behind it
        auto const& began = *pump_;
        history_.clear();
        historyHeld_ = 0;
        boots_ = began.epochKnown() ? bootWords(which.epoch, began.sessionEpoch()) : std::nullopt;
        tellRtt(W::RttSession{.number = pumpSession_,
                              .epoch  = began.sessionEpoch(),
                              .fenced = began.epochKnown(),
                              .boots  = boots_});
        boundary_ = began.staleSkipped() || boundary_.value_or(began.openedUnread());
        join_     = Join{.position = position_, .told = told_, .whole = *boundary_};
        begin_    = join_;
        return std::nullopt;
    }

    // The words behind the epoch at `at`, as the real probe's pump reads them with it at a session's beginning.
    std::optional<uc_log::probe::BootWords> bootWords(std::uint32_t at,
                                                      std::uint32_t epoch) {
        std::array<std::byte, uc_log::probe::bootWordCount * 4> raw{};
        Environment                                             environment{*this};
        if(!environment.read(at, raw)) { return std::nullopt; }
        std::array<std::uint32_t, uc_log::probe::bootWordCount> words{};
        for(std::size_t i = 0; i != raw.size(); ++i) {
            words.at(i / 4) |= std::to_integer<std::uint32_t>(raw.at(i)) << (8U * (i % 4));
        }
        if(words[0] != epoch) { return std::nullopt; }
        return uc_log::probe::bootWordsOf(words);
    }

    // Whether every place keeps less than streamRoom of blocks not acknowledged.
    [[nodiscard]] bool streamHasRoom() const {
        if(!streamRoom) { return true; }
        return std::ranges::all_of(places_, [this](Place const& place) {
            std::size_t held{};
            for(auto const& block : place.blocks) { held += block.second.size(); }
            return held < *streamRoom;
        });
    }

    // Whether anybody reads the pump's session: a client that is there, or one away that is read for.
    [[nodiscard]] bool sessionRead() const {
        return rttClients() != 0 || std::ranges::any_of(places_, &Place::reading);
    }

    // The pump reads for the clients that are there, and for those away it reads on for; its session is kept for a
    // place away that was read for.
    void stopUnread() {
        bool const held = std::ranges::any_of(places_, [](Place const& place) {
            return place.away && place.readFor;
        });
        if(!sessionRead() && !held) {
            pump_.reset();
            join_.reset();
        }
    }

    // The probe itself ends the boot (its reset of the target, its flashing): a session nobody reads - kept for a
    // place away - ends there as by a boot the pump saw, told to the places that are kept. One that is read goes
    // on: its passes meet the boot.
    void endUnreadSession() {
        if(!pump_ || sessionRead() || keepsHeldAcrossReset) { return; }
        pump_.reset();
        join_.reset();
        tellRtt(W::RttEvent{.what = RttChange::reinit, .ring = 0, .bytes = 0});
        boundary_ = true;
    }

    std::expected<W::Reply,
                  Refusal>
    openRtt(Session&          session,
            W::RttOpen const& open) {
        if(onRttOpen) { onRttOpen(); }
        lastRttOpen          = open;
        bool const hasStream = std::ranges::any_of(streams_, [&](auto const& s) {
            return s->open && s->session == session.id;
        });
        if(!hasStream) { return std::unexpected{Refusal{.why = Failure::badRequest}}; }
        auto which      = open;
        which.lossless  = false;   // not part of which block it is
        which.announced = 0;
        which.resume.reset();
        which.fromBeginning = false;
        if(pump_ && !(pumpOpened_ == which)) {
            if(rttClients() != 0) { return std::unexpected{Refusal{.why = Failure::busy}}; }
            // a pump that reads for clients away only gives way to the one that is here and opens another block
            pump_.reset();
            join_.reset();
        }
        // where in the stream it reads: where it is, the place kept for it, or a new one
        Place*                       kept{};
        std::optional<std::uint64_t> has{};   // the last block the client says it has
        if(!session.rtt && open.resume) {
            has = open.resume->last;
            for(auto& place : places_) {
                if(place.away && place.token != 0 && place.token == open.resume->token) {
                    kept = &place;
                }
            }
            if(kept != nullptr && keepsNothing) {
                places_.remove_if([&](Place const& place) { return &place == kept; });
                kept = nullptr;
            }
        }
        bool const fresh = !session.rtt && kept == nullptr;
        if(fresh) {
            // what was left of a place it closed and does not name
            places_.remove_if([&](Place const& place) { return place.session == session.id; });
        }
        bool const begins = !pump_;
        if(begins) {
            if(auto const refused = beginSession(which)) { return std::unexpected{*refused}; }
        }
        std::optional<Join> joins{};   // where a new place begins; none: the stream's head
        if(kept != nullptr) {
            if(has) {
                while(!kept->blocks.empty() && kept->blocks.front().first <= *has) {
                    kept->blocks.pop_front();
                    if(kept->sent != 0) { --kept->sent; }
                }
            }
            if(std::exchange(kept->again, false)) { kept->sent = 0; }
            kept->until.reset();
            kept->away          = false;
            kept->reading       = false;
            kept->readFor       = false;
            kept->pausedFor     = false;
            kept->readAfter     = false;
            kept->closedForGood = false;
            kept->session       = session.id;
            ++rttResumes;
        } else if(fresh) {
            joins = joinPoint(begins);
            if(!pump_) {
                // the reading up met the session's end (a boot): this client begins the next one
                if(auto const refused = beginSession(which)) { return std::unexpected{*refused}; }
                joins = held();
            }
            // behind the client's own reset (RttOpen::fromBeginning): the session from its beginning, while held
            if(open.fromBeginning && begin_ && holds(*begin_)) { joins = begin_; }
            auto& place   = places_.emplace_back();
            place.token   = open.lossless ? (std::uint64_t{run} << 32U) | ++tokens_ : 0U;
            place.session = session.id;
            if(joins) {
                for(auto const& [position, frame] : history_) {
                    if(position >= joins->position) { place.blocks.emplace_back(position, frame); }
                }
            }
        }
        session.rtt = true;
        ++rttOpens;
        if(!pump_) {
            return std::unexpected{Refusal{.why = Failure::noRttBlock}};
        }   // (it runs: begun above)
        auto const&  pump  = *pump_;
        auto const*  place = placeOf(session);
        W::RttOpened opened{
          .session      = pumpSession_,
          .epoch        = pump.sessionEpoch(),
          .fenced       = pump.epochKnown(),
          .boots        = boots_,
          .staleSkipped = pump.staleSkipped(),
          .up           = {},
          .down         = {},
          .told         = {},
          .token        = place != nullptr ? place->token : 0U,
          .resumed      = !fresh,
          .start        = !fresh ? PlaceStart::kept
                        : !joins ? PlaceStart::behind
                                 : (joins->whole ? PlaceStart::record : PlaceStart::readBefore)};
        if(fresh && startTold) { opened.start = *startTold; }
        for(auto const& ring : pump.up()) {
            opened.up.push_back(
              RttRing{.size = ring.size, .namePointer = ring.namePointer, .flags = ring.flags});
        }
        for(auto const& ring : pump.down()) {
            opened.down.push_back(
              RttRing{.size = ring.size, .namePointer = ring.namePointer, .flags = ring.flags});
        }
        for(std::size_t i = 0; i != pump.up().size(); ++i) {
            opened.told.push_back(joins ? joins->told[i] : told_[i]);
        }
        lastRttOpened = opened;
        flush();
        return opened;
    }

    // Every ring read up to its write offset, as far as drainPasses passes get. True: the last pass found nothing
    // more.
    bool drainRings() {
        for(unsigned pass = 0; pass != drainPasses && pump_; ++pass) {
            if(!pumpPass(uc_log::host_rtt::Cap::none)) { return true; }
        }
        return !pump_;
    }

    std::expected<W::Reply,
                  Refusal>
    rtt(Session&       session,
        W::Body const& body) {
        if(auto const* const open = std::get_if<W::RttOpen>(&body)) {
            return openRtt(session, *open);
        }
        if(auto const* const write = std::get_if<W::RttWrite>(&body)) {
            if(!pump_) { return std::unexpected{Refusal{.why = Failure::badRequest}}; }
            Environment environment{*this};
            auto const  taken
              = pump_->write(environment, write->ring, std::span<std::byte const>{write->data});
            if(!taken) { return std::unexpected{Refusal{.why = Failure::accessFault}}; }
            return W::RttWritten{.taken = static_cast<std::uint16_t>(*taken)};
        }
        if(std::holds_alternative<W::RttDrain>(body)) {
            if(!pump_) { return std::unexpected{Refusal{.why = Failure::badRequest}}; }
            ++rttDrains;
            bool const complete = drainRings();
            auto const mark     = ++marks_;
            if(!marksLost) {
                tellRtt(W::RttEvent{.what = RttChange::mark, .ring = 0, .bytes = mark});
            }
            return W::RttDrained{.mark = mark, .complete = complete};
        }
        // RttClose
        auto const& close = std::get<W::RttClose>(body);
        if(!session.rtt && close.place != 0) {
            // the place of an earlier connection of this client: not read for any more
            lastRttClose = close;
            for(auto& place : places_) {
                if(place.token == close.place && place.away) {
                    // (what was read for it stays its: readFor keeps the pump's session)
                    ++placeCloses;
                    place.reading       = false;
                    place.pausedFor     = false;
                    place.readAfter     = false;
                    place.closedForGood = true;
                }
            }
            stopUnread();
            return W::RttClosed{.mark = 0};
        }
        if(!session.rtt) { return W::RttClosed{.mark = 0}; }
        ++rttCloses;
        lastRttClose = close;
        static_cast<void>(drainRings());
        if(onRttClose) { onRttClose(close); }
        auto const mark = ++marks_;
        if(!marksLost) { tellRtt(W::RttEvent{.what = RttChange::mark, .ring = 0, .bytes = mark}); }
        if(auto* const place = placeOf(session)) {
            // handed nothing behind the mark; kept for its return if it asked for every byte
            place->until     = position_;
            place->away      = true;
            place->pausedFor = close.resetPause.count() != 0;
        }
        session.rtt = false;
        stopUnread();
        return W::RttClosed{.mark = mark};
    }

    // the client of session `index` is gone
    void closed(std::size_t index) {
        auto& session = sessions_[index];
        if(auto* const place = placeOf(session)) {
            if(place->token != 0) {
                place->away      = true;
                place->again     = true;
                place->reading   = session.rtt;
                place->readFor   = session.rtt;
                place->readAfter = !session.rtt && place->pausedFor;
                place->session   = 0;
            } else {
                places_.remove_if([&](Place const& p) { return &p == place; });
            }
        }
        session.rtt = false;
        stopUnread();
        // a profile is its client's: gone with it
        if(profiling_ && profiling_->session == session.id) { profiling_.reset(); }
        // a flashing too: ended as a FlashEnd would (flashFailed where it erased or programmed and did not verify),
        // and the target reset to run
        if(flashing_ && flashing_->session == session.id) {
            ++flashAbandoned;
            static_cast<void>(flashingDone(*flashing_));
        }
    }

    // ---- the flash
    // A unit as its FlashPlan left it, and what became of it.
    struct UnitState {
        std::uint16_t                              present{};
        std::uint16_t                              wanted{};
        std::array<FlashErase, 2>                  erase{};
        std::map<unsigned, std::vector<std::byte>> staged{};   // by sector index
        std::uint16_t                              stored{};
        bool                                       stage{};   // holds one of the slots
        bool                                       erased{};
        bool                                       programmed{};
        std::uint16_t                              verified{};
        bool refused{};   // its FlashVerify refused (flash): plan again
    };

    enum class CallKind : std::uint8_t { erase, program, programFirst, flush };

    struct Call {
        CallKind          what{};
        std::uint32_t     unit{};
        Clock::time_point begun{};
        Clock::time_point ends{};
    };

    struct Flashing {
        std::uint16_t                         session{};
        bool                                  planning{true};
        std::map<std::uint32_t, UnitState>    units{};
        std::uint32_t                         first{};
        bool                                  firstWanted{};
        std::optional<std::vector<std::byte>> firstStaged{};
        bool                                  firstProgrammed{};
        bool                                  firstVerified{};
        std::optional<Call>                   call{};
        Clock::time_point         at{};   // the engine's own time: as far as it has worked
        bool                      readable{true};
        bool                      ending{};
        unsigned                  endPendingLeft{};
        std::uint32_t             sectors{};
        std::uint32_t             programmed{};
        std::uint32_t             erasedSectors{};
        std::uint32_t             erasedHalves{};
        std::uint32_t             erasedBlocks{};
        std::uint32_t             retries{};
        bool                      control{};
        bool                      touched{};   // an erase or a program begun
        std::optional<FlashFault> fault{};
    };

    // A block to every open stream but those of `session`.
    template<typename Event>
    void tellOthers(std::uint16_t session,
                    Event const&  event) {
        std::vector<std::byte> frame;
        Frame::append(frame,
                      W::Block{.at = ProbeTime{++time_}, .position = std::nullopt, .body = event});
        for(auto& s : streams_) {
            if(s->open && s->session != session) {
                s->out.insert(s->out.end(), frame.begin(), frame.end());
            }
        }
    }

    [[nodiscard]] bool allVerified(Flashing const& f) const {
        for(auto const& [address, unit] : f.units) {
            auto const rest = static_cast<std::uint16_t>(unit.present & ~firstBit(f, address));
            if((unit.verified & rest) != rest) { return false; }
        }
        return true;
    }

    // The flashing `done` (a copy of flashing_, which goes) ends: the others are told how (flashEnd where every unit
    // and the first sector are verified, flashFailed else, or `how`), and what it did is the answer to its FlashEnd.
    W::FlashEnded endFlashing(Flashing const&              done,
                              std::optional<SessionChange> how = std::nullopt) {
        // the flash as it was, or holding the image whole
        bool const verified = !done.touched || (done.firstVerified && allVerified(done));
        auto const told
          = how.value_or(verified ? SessionChange::flashEnd : SessionChange::flashFailed);
        auto const& session = sessions_[done.session - 1U];
        tellOthers(done.session,
                   W::SessionEvent{.session = done.session, .what = told, .client = session.name});
        flashTold_ = told;
        W::FlashEnded ended{.pending       = false,
                            .sectors       = done.sectors,
                            .equal         = done.sectors - std::min(done.sectors, done.programmed),
                            .programmed    = done.programmed,
                            .erasedSectors = done.erasedSectors,
                            .erasedHalves  = done.erasedHalves,
                            .erasedBlocks  = done.erasedBlocks,
                            .retries       = done.retries,
                            .rung          = FlashRung::rosc,
                            .readFellBack  = false,
                            .control       = done.control,
                            .times         = {},
                            .fault         = done.fault};
        if(!(done.firstVerified && allVerified(done)) && done.touched && !ended.fault) {
            ended.fault = FlashFault{.address = done.first, .stage = FlashStage::unverified};
        }
        flashing_.reset();   // `done` may be it: not read from here on
        lastFlashEnded = ended;
        return ended;
    }

    // The flashing `done` ended for its client, and the target reset by the probe: to run, or halted at its vector
    // (`halt`).
    // `done` may be flashing_ itself, which goes in endFlashing: not read behind that.
    W::FlashEnded flashingDone(Flashing const&              done,
                               bool                         halt = false,
                               std::optional<SessionChange> how  = std::nullopt) {
        auto const session = done.session;
        auto       ended   = endFlashing(done, how);
        // a failed flashing whose closing reset lets the target run: a reset that ended, told right behind the
        // flashFailed (as Service.hpp's closedFlashing)
        if(flashTold_ == SessionChange::flashFailed && !halt) {
            tellOthers(session,
                       W::SessionEvent{.session = session,
                                       .what    = SessionChange::resetEnd,
                                       .client  = sessions_[session - 1U].name});
        }
        ++resets;
        haltOnReset = halt;
        coreReset();
        return ended;
    }

    // `session`'s flashing begins: the core halted in the chip's flash routines, the others told who flashes, and a
    // running profile ended - what it sampled up to here told its client, the flashBegin in front of it the reason
    // (Wire.hpp FlashBegin; ProfileEnd has no word of its own for it).
    void beginFlashing(Session const& session) {
        ++flashBegins;
        targetTaken(session);
        flashing_     = Flashing{.session = session.id, .at = Clock::now()};
        registers[15] = flashRoutinesPc;
    }

    // What a FlashBegin does before the flash is ready, whether it gets ready or not: the others told who flashes, the
    // rings read up (what they hold is the ending boot's last words; as Service.hpp's FlashBegin), the core halted, a
    // running profile ended.
    void targetTaken(Session const& session) {
        tellOthers(session.id,
                   W::SessionEvent{.session = session.id,
                                   .what    = SessionChange::flashBegin,
                                   .client  = session.name});
        static_cast<void>(drainRings());
        endUnreadSession();
        halted = true;
        if(profiling_) {
            profiling_->until   = Clock::now();
            profiling_->stopped = true;
            profileWork(true);
            profiling_.reset();
        }
    }

    // What a client may ask while one flashes (Service.hpp whileFlashing): anyone what touches no target (a
    // SettingsWrite changes the SWD clock, a Reboot lets the target go: they do), another client its Detach, the
    // flashing client its flash requests but FlashBegin.
    static bool servedWhileFlashing(W::Body const& body,
                                    bool           owner) {
        bool const anyone
          = std::holds_alternative<W::Status>(body) || std::holds_alternative<W::Health>(body)
         || std::holds_alternative<W::Settings>(body) || std::holds_alternative<W::RttClose>(body)
         || std::holds_alternative<W::ProfileStop>(body);
        bool const itself = std::holds_alternative<W::FlashPlan>(body)
                         || std::holds_alternative<W::FlashData>(body)
                         || std::holds_alternative<W::FlashSync>(body)
                         || std::holds_alternative<W::FlashVerify>(body)
                         || std::holds_alternative<W::FlashEnd>(body);
        return anyone || (owner ? itself : std::holds_alternative<W::Detach>(body));
    }

    [[nodiscard]] std::span<std::byte> flashSectorAt(std::uint32_t address) {
        return std::span{regions.at(flashBase)}.subspan(address - flashBase, flashSector);
    }

    [[nodiscard]] std::uint16_t firstBit(Flashing const& f,
                                         std::uint32_t   unit) const {
        if(f.planning || f.first < unit || f.first - unit >= flashBlock) { return 0; }
        return static_cast<std::uint16_t>(1U << ((f.first - unit) / flashSector));
    }

    [[nodiscard]] std::uint32_t unitOf(std::uint32_t address) const {
        return flashBase + ((address - flashBase) / flashBlock) * flashBlock;
    }

    // A refusal of `sector` at `stage` the test set, used up once.
    bool refused(std::uint32_t sector,
                 FlashStage    stage,
                 Failure*      why = nullptr) {
        for(auto& r : flashRefusals) {
            if(r.sector == sector && r.stage == stage && r.times != 0) {
                --r.times;
                if(why != nullptr) { *why = r.why; }
                return true;
            }
        }
        return false;
    }

    static unsigned bits(std::uint32_t v) { return static_cast<unsigned>(std::popcount(v)); }

    // Units holding a stage, the first sector's stage held, one more for a call of none of them or a flash not
    // readable yet: FlashSynced::pending.
    [[nodiscard]] std::uint8_t pendingOf(Flashing const& f) const {
        unsigned n{};
        for(auto const& [address, unit] : f.units) {
            if(unit.stage) { ++n; }
        }
        // the first sector waits for every unit's sum (Flasher::pending)
        if(f.firstStaged && !f.firstProgrammed && allVerified(f)) { ++n; }
        // an erase or a program of a unit that holds a stage is that stage's (Flasher::pending)
        bool const callOfAStage
          = f.call && (f.call->what == CallKind::program || f.call->what == CallKind::erase)
         && f.units.at(f.call->unit).stage;
        if((f.call && !callOfAStage) || (!f.call && !f.readable)) { ++n; }
        return static_cast<std::uint8_t>(n);
    }

    [[nodiscard]] unsigned stagesTaken(Flashing const& f) const {
        return static_cast<unsigned>(
          std::ranges::count_if(f.units, [](auto const& entry) { return entry.second.stage; }));
    }

    // The next call the engine starts at its own time, as Flasher::step picks it; false: none.
    bool startNext(Flashing& f) {
        if(f.ending || f.planning) { return false; }
        auto const start = [&](CallKind what, std::uint32_t unit, std::chrono::microseconds takes) {
            f.call     = Call{.what = what, .unit = unit, .begun = f.at, .ends = f.at + takes};
            f.readable = false;
            f.touched  = f.touched || what != CallKind::flush;
            return true;
        };
        // a unit erased and fully staged: its program
        for(auto& [address, unit] : f.units) {
            auto const program = static_cast<std::uint16_t>(unit.wanted & ~firstBit(f, address));
            if(unit.erased && !unit.programmed && program != 0
               && (unit.stored & program) == program)
            {
                return start(CallKind::program, address, programSectorTime * bits(program));
            }
        }
        // the first sector: every unit verified
        if(f.firstWanted && f.firstStaged && !f.firstProgrammed && allVerified(f)
           && f.units.at(unitOf(f.first)).erased)
        {
            return start(CallKind::programFirst, unitOf(f.first), programSectorTime);
        }
        // the next unit not erased, in rising order from the one holding the first sector
        for(auto& [address, unit] : f.units) {
            if(unit.wanted == 0 || unit.erased) { continue; }
            std::chrono::microseconds takes{};
            for(unsigned half = 0; half != 2; ++half) {
                auto const sectorsOfHalf
                  = static_cast<std::uint16_t>((std::uint32_t{unit.wanted} >> (8 * half)) & 0xFFU);
                switch(unit.erase[half]) {
                case FlashErase::none:    break;
                case FlashErase::sectors: takes += eraseSectorTime * bits(sectorsOfHalf); break;
                case FlashErase::half:    takes += eraseHalfTime; break;
                case FlashErase::block:   takes = half == 0 ? eraseBlockTime : takes; break;
                }
            }
            return start(CallKind::erase, address, takes);
        }
        if(!f.readable) { return start(CallKind::flush, 0, flushTime); }
        return false;
    }

    // What the call that ended did to the flash.
    void finish(Flashing&   f,
                Call const& call) {
        switch(call.what) {
        case CallKind::erase:
            {
                auto& unit = f.units.at(call.unit);
                for(unsigned n = 0; n != Limit::unitSectors; ++n) {
                    auto const kind = unit.erase[n / 8];
                    bool const hit  = kind == FlashErase::block || kind == FlashErase::half
                                   || (kind == FlashErase::sectors
                                       && ((std::uint32_t{unit.wanted} >> n) & 1U) != 0);
                    auto const at   = call.unit + n * flashSector;
                    if(hit && !refused(at, FlashStage::erase)) {
                        std::ranges::fill(flashSectorAt(at), std::byte{0xFF});
                    }
                }
                if(unit.erase[0] == FlashErase::block) {
                    ++f.erasedBlocks;
                } else {
                    for(unsigned half = 0; half != 2; ++half) {
                        if(unit.erase[half] == FlashErase::half) { ++f.erasedHalves; }
                        if(unit.erase[half] == FlashErase::sectors) {
                            f.erasedSectors
                              += bits((std::uint32_t{unit.wanted} >> (8 * half)) & 0xFFU);
                        }
                    }
                }
                unit.erased     = true;
                unit.programmed = (unit.wanted & ~firstBit(f, call.unit)) == 0;
                break;
            }
        case CallKind::program:
            {
                auto& unit = f.units.at(call.unit);
                for(auto const& [n, bytes] : unit.staged) {
                    auto const at     = call.unit + n * flashSector;
                    auto       sector = flashSectorAt(at);
                    std::ranges::copy(bytes, sector.begin());
                    if(refused(at, FlashStage::program)) { sector[0] ^= std::byte{0x01}; }
                    flashProgramOrder.push_back(at);
                    ++f.programmed;
                    ++flashProgrammed;
                }
                unit.staged.clear();
                unit.programmed = true;
                unit.stage      = false;
                break;
            }
        case CallKind::programFirst:
            {
                auto sector = flashSectorAt(f.first);
                if(f.firstStaged) { std::ranges::copy(*f.firstStaged, sector.begin()); }
                if(refused(f.first, FlashStage::program)) { sector[0] ^= std::byte{0x01}; }
                flashProgramOrder.push_back(f.first);
                ++f.programmed;
                ++flashProgrammed;
                f.firstProgrammed = true;
                break;
            }
        case CallKind::flush: f.readable = true; break;
        }
    }

    // The engine at `now`: every call that ended by then finished, the next ones started.
    void stepTo(Flashing&         f,
                Clock::time_point now) {
        while(true) {
            if(f.call) {
                if(flashHangs || f.call->ends > now) { break; }
                f.at         = f.call->ends;
                auto const c = *f.call;
                f.call.reset();
                finish(f, c);
                continue;
            }
            if(!startNext(f)) { break; }
        }
        f.at = std::max(f.at, now);
    }

    // FlashSync: on for flashSyncMost, less where a program ends or nothing is pending; the answer then.
    std::uint8_t sync(Flashing& f) {
        auto const now = Clock::now();
        auto const until
          = std::max(now, f.at) + std::chrono::duration_cast<Clock::duration>(flashSyncMost);
        stepTo(f, now);
        while(pendingOf(f) != 0) {
            if(!f.call || flashHangs || f.call->ends > until) {
                stepTo(f, until);
                break;
            }
            bool const program = f.call->what != CallKind::erase;
            stepTo(f, f.call->ends);
            if(program) { break; }
        }
        answerHeld_ = std::chrono::duration_cast<std::chrono::milliseconds>(f.at - now);
        return pendingOf(f);
    }

    std::expected<W::Reply,
                  Refusal>
    plan(Flashing&           f,
         W::FlashPlan const& request) {
        flashPlans.push_back(request);
        auto const refuse = [](Failure why) { return std::unexpected{Refusal{.why = why}}; };
        std::uint64_t const offset = std::uint64_t{request.address} - flashBase;
        if(request.address < flashBase || offset % flashBlock != 0 || offset >= flashSize
           || request.crcs.size() != bits(request.present))
        {
            return refuse(Failure::badRequest);
        }
        auto const known = f.units.find(request.address);
        if(!f.planning && (known == f.units.end() || !known->second.refused)) {
            return refuse(Failure::badRequest);
        }
        if(!f.planning && (known->second.stage || (f.call && f.call->unit == request.address))) {
            return refuse(Failure::badRequest);
        }
        Failure why{};
        for(unsigned n = 0; n != Limit::unitSectors; ++n) {
            if(((std::uint32_t{request.present} >> n) & 1U) != 0
               && refused(request.address + n * flashSector, FlashStage::plan, &why))
            {
                return refuse(why);
            }
        }
        // a unit planned again that holds the image's first sector (its client leaves that sector out of `present`):
        // the probe keeps it the image's, and the sector goes again - erased, staged, programmed and verified anew
        auto const    firstHere = firstBit(f, request.address);
        UnitState     unit{.present = static_cast<std::uint16_t>(request.present | firstHere)};
        std::uint16_t owned{firstHere};
        std::size_t   crc{};
        for(unsigned n = 0; n != Limit::unitSectors; ++n) {
            auto const at     = request.address + n * flashSector;
            auto const sector = flashSectorAt(at);
            if(((std::uint32_t{request.present} >> n) & 1U) != 0) {
                owned     = static_cast<std::uint16_t>(owned | (1U << n));
                bool same = uc_log::printer::crc32(sector) == request.crcs[crc++];
                if(!same && flashCrcCollides == at) { same = true; }
                // a unit planned again is written again whole, whatever the CRCs say (Flasher::plan: they cannot see
                // a CRC-32 collision)
                if(!same || !f.planning) {
                    unit.wanted = static_cast<std::uint16_t>(unit.wanted | (1U << n));
                }
            } else if(std::ranges::all_of(sector, [](std::byte b) { return b == std::byte{0xFF}; }))
            {
                owned = static_cast<std::uint16_t>(owned | (1U << n));
            }
        }
        if(owned == 0xFFFF && bits(unit.wanted) >= blockFrom) {
            unit.wanted = unit.present;
            unit.erase  = {FlashErase::block, FlashErase::block};
        } else {
            for(unsigned half = 0; half != 2; ++half) {
                auto const mask   = static_cast<std::uint16_t>(0xFFU << (8 * half));
                auto const wanted = static_cast<std::uint16_t>(unit.wanted & mask);
                if((owned & mask) == mask && bits(wanted) >= halfFrom) {
                    unit.wanted = static_cast<std::uint16_t>(unit.wanted | (unit.present & mask));
                    unit.erase[half] = FlashErase::half;
                } else {
                    unit.erase[half] = wanted != 0 ? FlashErase::sectors : FlashErase::none;
                }
            }
        }
        if(f.planning) {
            f.sectors += bits(request.present);
        } else {
            ++f.retries;
        }
        f.units[request.address] = unit;
        // planned again: the image's first sector wanted where this unit holds it or wants anything (as the engine's
        // Flasher::plan) - erased again where it was not yet, programmed last
        if(!f.planning && (firstHere != 0 || unit.wanted != 0)) {
            if(firstHere != 0) {
                f.firstStaged.reset();
                f.firstProgrammed = false;
                f.firstVerified   = false;
            }
            wantFirst(f);
        }
        return W::FlashPlanned{.wanted
                               = static_cast<std::uint16_t>((unit.wanted & request.present)
                                                            | std::exchange(flashPlanWantsMore, 0)),
                               .erase = unit.erase};
    }

    // The image's first sector wanted: its unit erases it (by its own sector erase where its half had none).
    void wantFirst(Flashing& f) {
        f.firstWanted    = true;
        auto const unit  = unitOf(f.first);
        auto&      first = f.units.at(unit);
        first.wanted     = static_cast<std::uint16_t>(first.wanted | firstBit(f, unit));
        auto& half       = first.erase[(f.first - unit) / flashSector / 8];
        if(half == FlashErase::none) { half = FlashErase::sectors; }
    }

    // The first FlashData ends the planning: the image's first sector is the lowest one planned, wanted if anything is.
    void endPlanning(Flashing& f) {
        f.planning                  = false;
        auto const& [address, unit] = *f.units.begin();
        f.first
          = address + static_cast<std::uint32_t>(std::countr_zero(unit.present)) * flashSector;
        bool const any = std::ranges::any_of(f.units, [](auto const& entry) {
            return entry.second.wanted != 0;
        });
        if(any || flashFirstSectorAlways) { wantFirst(f); }
    }

    std::expected<W::Reply,
                  Refusal>
    data(Flashing&           f,
         W::FlashData const& request) {
        auto const refuse = [](Failure why) { return std::unexpected{Refusal{.why = why}}; };
        if(f.planning) {
            if(f.units.empty()) { return refuse(Failure::badRequest); }
            endPlanning(f);
        }
        std::uint64_t const offset = std::uint64_t{request.address} - flashBase;
        if(request.address < flashBase || offset % flashSector != 0 || offset >= flashSize
           || request.data.size() != flashSector)
        {
            return refuse(Failure::badRequest);
        }
        auto const at   = unitOf(request.address);
        auto const unit = f.units.find(at);
        auto const n    = (request.address - at) / flashSector;
        if(unit == f.units.end() || ((std::uint32_t{unit->second.wanted} >> n) & 1U) == 0) {
            return refuse(Failure::badRequest);
        }
        // a unit's stage is taken before its sector is written into it, and kept when the sector arrives corrupt (as
        // Flasher::data: its host sends it again)
        auto& u = unit->second;
        if(request.address != f.first && !u.stage) {
            if(stagesTaken(f) >= flashSlots) {
                ++flashNoStage;
                return refuse(Failure::busy);
            }
            u.stage         = true;
            flashStagesMost = std::max(flashStagesMost, stagesTaken(f));
        }
        if(refused(request.address, FlashStage::staged)
           || uc_log::printer::crc32(request.data) != request.crc)
        {
            ++flashCorrupts;
            return refuse(Failure::corrupt);
        }
        if(request.address == f.first) {
            f.firstStaged = request.data;
        } else {
            u.staged[n] = request.data;
            u.stored    = static_cast<std::uint16_t>(u.stored | (1U << n));
        }
        ++flashStored;
        return W::FlashStored{};
    }

    std::expected<W::Reply,
                  Refusal>
    verify(Flashing&             f,
           W::FlashVerify const& request) {
        flashVerifies.push_back(request);
        auto const refuse = [](Failure why) { return std::unexpected{Refusal{.why = why}}; };
        if(f.planning) { endPlanning(f); }
        auto const unit = f.units.find(request.address);
        if(unit == f.units.end() || (request.present & ~unit->second.present) != 0
           || request.present == 0)
        {
            return refuse(Failure::badRequest);
        }
        auto const firstOnly = request.present == firstBit(f, request.address);
        if((request.present & firstBit(f, request.address)) != 0 && (!firstOnly || !allVerified(f)))
        {
            return refuse(Failure::badRequest);
        }
        if(pendingOf(f) != 0 || flashVerifyBusyMore != 0) {
            flashVerifyBusyMore -= flashVerifyBusyMore != 0 ? 1U : 0U;
            ++flashVerifyBusy;
            return refuse(Failure::busy);
        }
        std::vector<std::byte> bytes;
        bool                   refusedHere{};
        for(unsigned n = 0; n != Limit::unitSectors; ++n) {
            if(((std::uint32_t{request.present} >> n) & 1U) == 0) { continue; }
            auto const at     = request.address + n * flashSector;
            auto const sector = flashSectorAt(at);
            bytes.insert(bytes.end(), sector.begin(), sector.end());
            refusedHere = refused(at, FlashStage::verify) || refusedHere;
        }
        boost::hash2::sha2_256 sha;
        sha.update(bytes.data(), bytes.size());
        auto const digest = sha.result();
        Sha256Sum  found{};
        std::copy_n(digest.data(), found.size(), found.begin());
        if(refusedHere || found != request.sha256) {
            unit->second.refused = true;
            f.fault              = FlashFault{.address  = request.address,
                                              .stage    = FlashStage::verify,
                                              .expected = request.sha256,
                                              .found    = found};
            return refuse(Failure::flash);
        }
        unit->second.refused = false;
        if(firstOnly) {
            f.firstVerified = true;
        } else {
            unit->second.verified
              = static_cast<std::uint16_t>(unit->second.verified | request.present);
        }
        if(std::ranges::adjacent_find(bytes, std::ranges::not_equal_to{}) != bytes.end()) {
            f.control = true;
        }
        if(f.fault && f.fault->address == request.address) { f.fault.reset(); }
        return W::FlashVerified{};
    }

    std::expected<W::Reply,
                  Refusal>
    flash(Session&       session,
          W::Body const& body) {
        answerHeld_ = flashAnswersTake;
        if(auto const* const begin = std::get_if<W::FlashBegin>(&body)) {
            static_cast<void>(begin);
            if(!session.attached) { return std::unexpected{Refusal{.why = Failure::notAttached}}; }
            if(session.core != 0) { return std::unexpected{Refusal{.why = Failure::badRequest}}; }
            if(flashBeginBusy != 0) {
                --flashBeginBusy;
                return std::unexpected{Refusal{.why = Failure::flashBusy}};
            }
            auto const why = flashSize == 0 ? std::optional{Failure::unsupported}
                                            : std::exchange(flashBeginFails, std::nullopt);
            if(why) {
                // refused once the target was taken: nothing written - the others told the end, the target reset to
                // run
                targetTaken(session);
                static_cast<void>(flashingDone(flashing_.emplace(Flashing{.session = session.id}),
                                               false,
                                               SessionChange::flashEnd));
                return std::unexpected{Refusal{.why = *why}};
            }
            beginFlashing(session);
            flashAsked.push_back(FlashAsked{.what = FlashAsk::begin});
            return W::FlashBegun{.base   = flashBase,
                                 .sector = flashSector,
                                 .block  = flashBlock,
                                 .size   = flashSizeFrom == FlashSizeFrom::unknown ? 0 : flashSize,
                                 .sizeFrom = flashSizeFrom,
                                 .jedec    = flashJedec,
                                 .slots    = flashSlots,
                                 .patience = flashPatience,
                                 .rung     = FlashRung::rosc,
                                 .clkSys   = flashClkSys,
                                 .readMode = FlashReadMode::quadEBh,
                                 .divisor  = 3};
        }
        auto const* const write = std::get_if<W::FlashData>(&body);
        if(write != nullptr) { flashWrites.push_back(*write); }
        if(write != nullptr && flashing_ && lineEndsFlashingAt == write->address) {
            lineEndsFlashingAt.reset();
            static_cast<void>(flashingDone(*flashing_));
        }
        if(!flashing_ || flashing_->session != session.id) {
            return std::unexpected{Refusal{.why = Failure::badRequest}};
        }
        auto& f = *flashing_;
        stepTo(f, Clock::now());
        if(auto const* const request = std::get_if<W::FlashPlan>(&body)) {
            flashAsked.push_back(
              FlashAsked{.what = FlashAsk::plan, .address = request->address, .unread = unread_});
            return plan(f, *request);
        }
        if(write != nullptr) {
            flashAsked.push_back(
              FlashAsked{.what = FlashAsk::data, .address = write->address, .unread = unread_});
            if(stopReadingAt == write->address) {
                stopReadingAt.reset();
                readsNothing_ = true;
            }
            if(cutAtFlashData == write->address) {
                cutAtFlashData.reset();
                cut();
                return std::unexpected{Refusal{.why = Failure::probe}};
            }
            auto answer = data(f, *write);
            stepTo(f, Clock::now());
            return answer;
        }
        if(std::holds_alternative<W::FlashSync>(body)) {
            flashAsked.push_back(FlashAsked{.what = FlashAsk::sync});
            ++flashSyncs;
            auto const pending = sync(f);
            answerHeld_ += flashAnswersTake;
            return W::FlashSynced{.pending = pending};
        }
        if(auto const* const request = std::get_if<W::FlashVerify>(&body)) {
            flashAsked.push_back(FlashAsked{.what = FlashAsk::verify, .address = request->address});
            return verify(f, *request);
        }
        auto const& end = std::get<W::FlashEnd>(body);
        lastFlashEnd    = end;
        flashAsked.push_back(FlashAsked{.what = FlashAsk::end});
        if(flashEndFault) { f.fault = std::exchange(flashEndFault, std::nullopt); }
        f.ending = true;
        if(f.call && flashHangs && Clock::now() - f.call->begun >= flashPatience) {
            // a call the chip never ends: given up by the probe after its patience, the chip reset by the end
            f.fault = FlashFault{.address = f.call->unit, .stage = FlashStage::busy};
            f.call.reset();
        }
        if(f.call || f.endPendingLeft < flashEndPending) {
            if(!f.call) { ++f.endPendingLeft; }
            ++flashEndsPending;
            return W::FlashEnded{.pending = true};
        }
        ++flashEnds;
        return flashingDone(f, end.halt);
    }

    [[nodiscard]] std::byte const* byteAt(std::uint32_t address) const {
        for(auto const& [base, bytes] : regions) {
            if(address >= base && address - base < bytes.size()) { return &bytes[address - base]; }
        }
        return nullptr;
    }

    [[nodiscard]] std::byte* byteAt(std::uint32_t address) {
        for(auto& [base, bytes] : regions) {
            if(address >= base && address - base < bytes.size()) { return &bytes[address - base]; }
        }
        return nullptr;
    }

    [[nodiscard]] std::array<std::byte,
                             Preamble::size>
    preamble() const {
        auto bytes = Preamble::bytes(hash);
        if(notAProbe) { bytes[0] = std::byte{'X'}; }
        return bytes;
    }

    // What a channel's read does when nothing is there: wait on the clock, or say the peer is gone.
    template<typename Out>
    std::size_t readFrom(Out&                 queue,
                         bool const&          dead,
                         std::span<std::byte> out,
                         Clock::time_point    deadline) {
        {
            std::scoped_lock<std::mutex> const lock{mutex};
            if(dead) { throw LinkError{"fake probe: connection cut"}; }
            if(!queue.empty()) {
                auto const n = std::min(out.size(), queue.size());
                std::copy_n(queue.begin(), n, out.begin());
                queue.erase(queue.begin(), queue.begin() + static_cast<std::ptrdiff_t>(n));
                return n;
            }
            if(gone) { throw LinkError{"fake probe: connection closed"}; }
        }
        Clock::sleep_until(deadline);
        return 0;
    }

    std::optional<Refusal> readBytes(Session&                session,
                                     AccessOp const&         op,
                                     std::vector<std::byte>& out) {
        if(op.address == dhcsrAddress && op.size == 4) {
            if(!heldInReset) {
                heldSince_.reset();
            } else if(!heldSince_) {
                heldSince_           = Clock::now();
                session.resetPending = true;   // (the reset it is held in)
            }
            bool const          lasts = heldSince_ && Clock::now() - *heldSince_ >= resetLasts;
            std::uint32_t const dhcsr
              = (halted ? 1U << 17U : 0U) | (sleeping ? 1U << 18U : 0U)
              | (lockedUp ? 1U << 19U : 0U) | (1U << 24U)
              | (std::exchange(session.resetPending, false) || lasts ? 1U << 25U : 0U);
            for(std::uint32_t i = 0; i != 4; ++i) {
                out.push_back(static_cast<std::byte>(dhcsr >> (8U * i)));
            }
            return std::nullopt;
        }
        for(std::uint32_t i = 0; i != op.size; ++i) {
            auto const* const b = byteAt(op.address + i);
            if(b == nullptr) { return Refusal{.why = Failure::accessFault, .at = 0}; }
            out.push_back(*b);
        }
        return std::nullopt;
    }

    std::expected<W::Reply,
                  Refusal>
    access(Session&         session,
           W::Access const& request) {
        ++accesses;
        W::Accessed answer{};
        std::size_t taken{};
        std::size_t readTotal{};
        for(std::size_t i = 0; i != request.ops.size(); ++i) {
            auto const&   op = request.ops[i];
            Refusal const here{.why = Failure::accessFault, .at = static_cast<std::uint8_t>(i)};
            switch(op.kind) {
            case AccessKind::read:
                readTotal += op.size;
                if(readTotal > Limit::accessBytes) {
                    return std::unexpected{
                      Refusal{.why = Failure::badRequest, .at = here.at}
                    };
                }
                if(readBytes(session, op, answer.data)) { return std::unexpected{here}; }
                break;
            case AccessKind::write:
                if(request.data.size() - taken < op.size) {
                    return std::unexpected{
                      Refusal{.why = Failure::badRequest, .at = here.at}
                    };
                }
                for(std::uint32_t k = 0; k != op.size; ++k) {
                    auto* const b = byteAt(op.address + k);
                    if(b == nullptr) { return std::unexpected{here}; }
                    *b = request.data[taken + k];
                }
                taken += op.size;
                break;
            case AccessKind::writeWord:
                wordWrites.push_back(WriteWord{.address = op.address, .value = op.value});
                if(byteAt(op.address) != nullptr && byteAt(op.address + 3) != nullptr) {
                    setWord(op.address, op.value);
                }
                break;
            }
        }
        return answer;
    }

    // The value of a wait, looked at every `lookEvery` until it is as waited for or the time is over. Nothing sleeps
    // under the probe's mutex: the answer is made at once, and its channel holds it back for as long as the wait
    // took (answerHeld_).
    std::expected<W::Reply,
                  Refusal>
    waitFor(W::Wait const& wait) {
        waits.push_back(wait);
        if(wait.size == 0 || wait.size > Limit::waitBytes) {
            return std::unexpected{Refusal{.why = Failure::badRequest}};
        }
        auto const value = [&]() -> std::optional<std::uint64_t> {
            std::uint64_t v{};
            for(std::uint32_t i = 0; i != wait.size; ++i) {
                auto const* const b = byteAt(wait.address + i);
                if(b == nullptr) { return std::nullopt; }
                v |= std::to_integer<std::uint64_t>(*b) << (8U * i);
            }
            return v & wait.mask;
        };
        auto const first = value();
        if(!first) { return std::unexpected{Refusal{.why = Failure::accessFault}}; }
        auto const asked = wait.value & wait.mask;
        auto const met   = [&](std::uint64_t now) {
            switch(wait.what) {
            case WaitFor::changed:  return now != *first;
            case WaitFor::equal:    return now == asked;
            case WaitFor::notEqual: return now != asked;
            case WaitFor::below:    return now < asked;
            case WaitFor::above:    return now > asked;
            }
            return false;
        };
        auto const timeout = std::chrono::duration_cast<std::chrono::microseconds>(wait.timeout);
        W::Waited  waited{.met    = met(*first),
                          .first  = *first,
                          .last   = *first,
                          .waited = {},
                          .looks  = 1};
        std::chrono::microseconds at{};
        while(!waited.met && at < timeout) {
            at = std::min(at + lookEvery, timeout);
            std::erase_if(changes, [&](Change const& change) {
                if(change.after > waitedInAll_ + at) { return false; }
                setWord(change.address, change.value);
                return true;
            });
            waited.last = value().value_or(waited.last);
            waited.met  = met(waited.last);
            ++waited.looks;
        }
        waitedInAll_ += at;
        waited.waited = std::chrono::duration_cast<ProbeTime>(at);
        answerHeld_   = at;
        return waited;
    }

    std::expected<W::Reply,
                  Refusal>
    handle(Session&       session,
           W::Body const& body) {
        ++requests;
        ++requestsByKind[body.index()];
        if(auto const* const hello = std::get_if<W::Hello>(&body)) {
            session.hello = true;
            session.name  = hello->client;
            clients.push_back(hello->client);
            return W::Welcome{.session = session.id,
                              .serial  = serial,
                              .run     = run,
                              .build   = build,
                              .uptime  = uptime,
                              .freed   = freed,
                              .start   = runStart};
        }
        if(!session.hello) { return std::unexpected{Refusal{.why = Failure::badRequest}}; }
        if(refuseNext) {
            auto const why = refuseNext.value_or(Failure::badRequest);
            refuseNext.reset();
            return std::unexpected{Refusal{.why = why}};
        }
        if(wrongReply) { return W::Done{}; }
        if(othersFlashBegins && !flashing_) {
            if(othersFlashBegins->after == 0U) {
                beginFlashing(sessions_.at(othersFlashBegins->session - 1U));
                othersFlashBegins.reset();
            } else {
                --othersFlashBegins->after;
            }
        }
        if(flashing_ && !servedWhileFlashing(body, flashing_->session == session.id)) {
            // its own client: FlashEnd first
            if(flashing_->session == session.id) {
                return std::unexpected{Refusal{.why = Failure::badRequest}};
            }
            if(othersFlashingEndsAfter == 0U) {
                // its client is done: its FlashEnd, its reset - the target is free for this request
                othersFlashingEndsAfter.reset();
                static_cast<void>(
                  flashingDone(*flashing_, othersFlashingResetHalts, SessionChange::flashEnd));
            } else {
                if(othersFlashingEndsAfter) { --*othersFlashingEndsAfter; }
                ++busyRefusals;
                return std::unexpected{Refusal{.why = Failure::busy}};
            }
        }
        if(auto const* const attach = std::get_if<W::Attach>(&body)) {
            lastAttach = *attach;
            ++attaches;
            if(attachFails) { return std::unexpected{Refusal{.why = *attachFails}}; }
            // Wire.hpp's Attach: a key that differs from the one held is tried and held once it opened the chip; one
            // that does not open it is not kept, and the held one goes back in for the others
            bool const tried   = attach->debugKey && attach->debugKey != heldKey;
            auto const entered = tried ? attach->debugKey : heldKey;
            if(lockedBy && entered != lockedBy) {
                return std::unexpected{Refusal{.why = Failure::locked}};
            }
            heldKey          = entered;
            attached         = true;
            session.attached = true;
            session.core     = attach->core;
            return W::Attached{.dpidr = dpidr,
                               .cpuid = cpuid,
                               .speed = std::min(attach->speedCap, fastest)};
        }
        if(std::holds_alternative<W::Status>(body)) {
            ++statusRequests;
            return W::ProbeStatus{
              .serial   = serial,
              .build    = build,
              .uptime   = ProbeTime{++time_},
              .sessions = static_cast<std::uint8_t>(sessions_.size()),
              .attached = attached,
              .dpidr    = attached ? dpidr : 0,
              .speed
              = slowedTo.value_or(attached ? std::min(lastAttach.speedCap, fastest) : fastest),
              .counters = Counters{.requests = requests, .slowerSteps = slowerSteps},
              .freed    = freed
            };
        }
        if(std::holds_alternative<W::Health>(body)) {
            ++healthRequests;
            // a loop that turns 50 000 times in a second of the probe's time, the network's 20 000 times
            health.at += ProbeTime{1000};
            health.turns += 50;
            health.netTurns += 20;
            return health;
        }
        if(auto const* const sequence = std::get_if<W::Sequence>(&body)) {
            sequences.push_back(*sequence);
            return W::Done{};
        }
        if(auto const* const transfer = std::get_if<W::Transfer>(&body)) {
            transfers.push_back(*transfer);
            W::Transferred answer{};
            for(auto const& op : transfer->ops) {
                answer.answers.push_back(
                  RawAnswer{.ack = 1, .parityOk = true, .data = op.read ? dpidr : 0});
            }
            return answer;
        }
        if(std::holds_alternative<W::Detach>(body)) {
            ++detaches;
            attached         = false;
            session.attached = false;
            return W::Done{};
        }
        // FlashBegin asks the session's own Attach; the other flash requests only a flashing (Service.hpp)
        if(std::holds_alternative<W::FlashBegin>(body) || std::holds_alternative<W::FlashPlan>(body)
           || std::holds_alternative<W::FlashData>(body)
           || std::holds_alternative<W::FlashSync>(body)
           || std::holds_alternative<W::FlashVerify>(body)
           || std::holds_alternative<W::FlashEnd>(body))
        {
            return flash(session, body);
        }
        if(std::holds_alternative<W::Settings>(body)) { return settings; }
        if(auto const* const write = std::get_if<W::SettingsWrite>(&body)) {
            if(write->settings.hostname.empty()) {
                return std::unexpected{
                  Refusal{.why = Failure::badSetting,
                          .at  = static_cast<std::uint8_t>(SettingField::hostname)}
                };
            }
            settings.stored               = write->settings;
            settings.running.swdClockMost = write->settings.swdClockMost;
            settings.running.leaveStuck   = write->settings.leaveStuck;
            return settings;
        }
        if(std::holds_alternative<W::Reboot>(body)) {
            ++reboots;
            attached = false;
            tell(W::ProbeRestart{.why = Restart::asked, .session = session.id});
            return W::Done{};
        }
        // (a reset of the whole chip needs no Attach: Wire.hpp Reset)
        if(auto const* const reset = std::get_if<W::Reset>(&body);
           !attached && (reset == nullptr || reset->kind == ResetKind::system))
        {
            return std::unexpected{Refusal{.why = Failure::notAttached}};
        }
        if(auto const* const request = std::get_if<W::Access>(&body)) {
            return access(session, *request);
        }
        if(std::holds_alternative<W::Halt>(body)) {
            halted = true;
            return W::Done{};
        }
        if(std::holds_alternative<W::Go>(body)) {
            ++goes;
            halted = false;
            return W::Done{};
        }
        if(std::holds_alternative<W::CoreStatus>(body)) {
            return CoreState{.halted = halted, .sleeping = sleeping, .lockedUp = lockedUp};
        }
        if(auto const* const read = std::get_if<W::ReadRegisters>(&body)) {
            if(!halted) { return std::unexpected{Refusal{.why = Failure::notHalted}}; }
            W::RegisterValues values{};
            for(std::size_t i = 0; i != registers.size(); ++i) {
                if(((read->which >> i) & 1U) != 0) { values.values.push_back(registers[i]); }
            }
            return values;
        }
        if(auto const* const write = std::get_if<W::WriteRegister>(&body)) {
            if(!halted) { return std::unexpected{Refusal{.why = Failure::notHalted}}; }
            if(write->index >= registers.size()) {
                return std::unexpected{Refusal{.why = Failure::badRequest}};
            }
            registers[write->index] = write->value;
            return W::Done{};
        }
        if(std::holds_alternative<W::ClearBreakpoints>(body)) {
            ++breakpointClears;
            return W::Done{};
        }
        if(auto const* const reset = std::get_if<W::Reset>(&body)) {
            ++resets;
            lastReset          = *reset;
            placeClosesAtReset = placeCloses;
            // what the rings hold is the ending boot's last words: read first, as a probe's Reset does
            static_cast<void>(drainRings());
            for(auto const& w : reset->before) { wordWrites.push_back(w); }
            if(reset->kind == ResetKind::line && !lineWired) {
                return std::unexpected{Refusal{.why = Failure::noReset}};
            }
            haltOnReset = reset->haltAtVector || reset->kind == ResetKind::rescue;
            coreReset();
            endUnreadSession();
            if(onReset) { onReset(*reset); }
            return W::Done{};
        }
        if(std::holds_alternative<W::RttOpen>(body) || std::holds_alternative<W::RttWrite>(body)
           || std::holds_alternative<W::RttDrain>(body)
           || std::holds_alternative<W::RttClose>(body))
        {
            return rtt(session, body);
        }
        if(auto const* const wait = std::get_if<W::Wait>(&body)) { return waitFor(*wait); }
        if(auto const* const start = std::get_if<W::ProfileStart>(&body)) {
            lastProfileStart = *start;
            // the blocks go out on the stream channel
            bool const hasStream = std::ranges::any_of(streams_, [&](auto const& s) {
                return s->open && s->session == session.id;
            });
            if(!hasStream || start->cores == 0 || (start->cores >> Limit::cores) != 0) {
                return std::unexpected{Refusal{.why = Failure::badRequest}};
            }
            if(profiling_) { return std::unexpected{Refusal{.why = Failure::busy}}; }
            ++profileStarts;
            auto const now = Clock::now();
            profiling_     = Profiling{.session = session.id,
                                       .run     = ++runs_,
                                       .cores   = start->cores,
                                       .began   = now,
                                       .until   = start->duration.count() == 0
                                                  ? std::nullopt
                                                  : std::optional{now + start->duration}};
            return W::ProfileStarted{.run = profiling_->run};
        }
        if(std::holds_alternative<W::ProfileStop>(body)) {
            ++profileStops;
            if(!profiling_ || profiling_->session != session.id) {
                return W::ProfileStopped{.run = 0};
            }
            auto const now = Clock::now();
            if(!profiling_->until || now < *profiling_->until) {
                profiling_->until   = now;
                profiling_->stopped = true;
            }
            return W::ProfileStopped{.run = profiling_->run};
        }
        return std::unexpected{Refusal{.why = Failure::unsupported}};
    }

    class Control final : public Channel {
    public:
        Control(FakeProbe& probe UC_LOG_LIFETIMEBOUND,
                std::size_t      session)
          : probe_{probe}
          , session_{session} {
            auto const mine = probe.preamble();
            out_.insert(out_.end(), mine.begin(), mine.end());
        }

        Control(Control const&)            = delete;
        Control& operator=(Control const&) = delete;

        ~Control() override {
            // the close tells the other sessions (a frame built, a flashing ended): a fake that cannot is a broken
            // test, ended here as an escaping exception would end it
            try {
                std::scoped_lock<std::mutex> const lock{probe_.mutex};
                if(!probe_.sessions_[session_].dead) { probe_.closed(session_); }
            } catch(...) { std::terminate(); }
        }

        void write(std::span<std::byte const> bytes,
                   Clock::time_point          deadline) override {
            {
                std::scoped_lock<std::mutex> const lock{probe_.mutex};
                if(!probe_.readsNothing_) {
                    take(bytes);
                    return;
                }
            }
            // a probe that reads nothing: the bytes wait in the socket's buffer until the writer gives up
            Clock::sleep_until(deadline);
            throw LinkError{"fake probe: the bytes were not taken by the deadline"};
        }

        std::size_t read(std::span<std::byte> out,
                         Clock::time_point    deadline) override {
            if(heldUntil_) {
                Clock::sleep_until(std::min(deadline, *heldUntil_));
                if(Clock::now() < *heldUntil_) { return 0; }
                heldUntil_.reset();
            }
            auto const n = probe_.readFrom(out_, probe_.sessions_[session_].dead, out, deadline);
            std::scoped_lock<std::mutex> const lock{probe_.mutex};
            for(auto left = n; left != 0 && !frames_.empty();) {
                auto const part = std::min(left, frames_.front());
                frames_.front() -= part;
                left -= part;
                if(frames_.front() == 0) { frames_.pop_front(); }
            }
            return n;
        }

    private:
        // what the client wrote, under the probe's lock: its requests answered
        void take(std::span<std::byte const> bytes) {
            if(probe_.gone) { throw LinkError{"fake probe: connection closed"}; }
            if(probe_.sessions_[session_].dead) { throw LinkError{"fake probe: connection cut"}; }
            probe_.work();
            static_cast<void>(in_.append(bytes));
            // a probe of another schema - or one that is no probe - says nothing more than its preamble
            if(served_.sniff(in_, probe_.hash) != Greeting::same || probe_.notAProbe) { return; }
            while(true) {
                W::Request request{};
                // the fake's output has no bound: room for every answer
                auto const taken
                  = served_.next(in_, std::numeric_limits<std::size_t>::max(), request);
                if(!taken) {
                    if(taken.error().fault != SessionFault::needMore) { probe_.gone = true; }
                    return;
                }
                probe_.unread_ = frames_.size();
                if(std::holds_alternative<W::FlashData>(request.body)) {
                    probe_.flashAheadMost = std::max(probe_.flashAheadMost, frames_.size());
                }
                auto result = probe_.handle(probe_.sessions_[session_], request.body);
                // the answer of a wait is there when the wait is over - and the answers behind it no sooner
                if(auto const held = std::exchange(probe_.answerHeld_, {}); held.count() != 0) {
                    auto const until = Clock::now() + held;
                    heldUntil_       = heldUntil_ ? std::max(*heldUntil_, until) : until;
                }
                if(probe_.silent) { continue; }
                std::vector<std::byte> frame;
                Server::Control::answer(
                  frame,
                  W::Answer{.tag    = probe_.wrongTag ? request.tag + 100 : request.tag,
                            .result = std::move(result)});
                out_.insert(out_.end(), frame.begin(), frame.end());
                frames_.push_back(frame.size());
            }
        }

        FakeProbe&                       probe_;
        std::size_t                      session_;
        std::deque<std::byte>            out_{};
        Inbox                            in_{};
        Server::Control                  served_{};
        std::optional<Clock::time_point> heldUntil_{};   // what is in out_ arrives then
        std::deque<std::size_t> frames_{};   // the answers in out_ not read whole, their bytes left
    };

    class Stream final : public Channel {
    public:
        Stream(FakeProbe& probe             UC_LOG_LIFETIMEBOUND,
               std::shared_ptr<StreamState> state)
          : probe_{probe}
          , state_{std::move(state)} {
            auto const mine = probe.preamble();
            state_->out.insert(state_->out.end(), mine.begin(), mine.end());
        }

        Stream(Stream const&)            = delete;
        Stream& operator=(Stream const&) = delete;

        ~Stream() override {
            std::scoped_lock<std::mutex> const lock{probe_.mutex};
            state_->open = false;
        }

        void write(std::span<std::byte const> bytes,
                   Clock::time_point /*deadline: the stream takes everything*/) override {
            std::scoped_lock<std::mutex> const lock{probe_.mutex};
            if(probe_.gone) { throw LinkError{"fake probe: connection closed"}; }
            auto& s = *state_;
            if(s.dead) { throw LinkError{"fake probe: connection cut"}; }
            static_cast<void>(s.in.append(bytes));
            // a client of another schema, or none, gets nothing on it
            if(s.served.sniff(s.in, probe_.hash) != Greeting::same) { return; }
            if(!s.open) {
                auto const session = s.served.opening(s.in);
                if(!session) { return; }
                s.session = *session;
                s.open    = true;
                std::vector<std::byte> frame;
                Server::Stream::tell(frame,
                                     W::Block{.at       = ProbeTime{++probe_.time_},
                                              .position = std::nullopt,
                                              .body     = W::StreamOpened{.session = s.session}});
                s.out.insert(s.out.end(), frame.begin(), frame.end());
            }
            // behind the StreamOpen: which of the pump's blocks the client has
            while(auto const position = s.served.nextAck(s.in)) {
                probe_.acknowledge(s.session, *position);
            }
        }

        std::size_t read(std::span<std::byte> out,
                         Clock::time_point    deadline) override {
            bool cutBehind{};
            {
                std::scoped_lock<std::mutex> const lock{probe_.mutex};
                if(probe_.onStreamRead) { probe_.onStreamRead(); }
                if(!probe_.gone && !state_->dead) { probe_.work(); }
                if(probe_.cutAfterBytes && !state_->out.empty()) {
                    // the rest was on its way when the connection died
                    auto const arrives = std::min(*probe_.cutAfterBytes, state_->out.size());
                    state_->out.erase(state_->out.begin() + static_cast<std::ptrdiff_t>(arrives),
                                      state_->out.end());
                    probe_.cutAfterBytes.reset();
                    cutBehind = true;
                }
            }
            if(cutBehind) { out = out.first(std::min(out.size(), state_->out.size())); }
            auto const n = probe_.readFrom(state_->out, state_->dead, out, deadline);
            if(cutBehind) {
                std::scoped_lock<std::mutex> const lock{probe_.mutex};
                probe_.cut();
            }
            return n;
        }

    private:
        FakeProbe&                   probe_;
        std::shared_ptr<StreamState> state_;
    };

    /// The newest blocks of the pump's session kept for a client that joins (the real probe's stream ring).
    static constexpr std::size_t historyBytes{std::size_t{64} * 1024};

    std::deque<Session>                       sessions_{};
    std::vector<std::shared_ptr<StreamState>> streams_{};
    std::uint64_t                             time_{};
    std::optional<Rings>                      pump_{};
    W::RttOpen pumpOpened_{};                              // which block it reads (lossless: false)
    std::optional<uc_log::probe::BootWords>    boots_{};   // as the pump's session began
    std::array<std::uint32_t, Limit::rttRings> told_{};
    bool                                       blockThere_{true};
    std::uint32_t                              marks_{};
    std::uint32_t                              pumpSession_{};
    std::uint32_t                              tokens_{};
    std::uint64_t                              position_{};   // of the next block of the pump
    // the session's newest blocks (position, frame), for a client that joins, and where it begins in them
    std::deque<std::pair<std::uint64_t, std::vector<std::byte>>> history_{};
    std::size_t                                                  historyHeld_{};
    std::optional<Join>                                          join_{};
    std::optional<Join> begin_{};   // where the session began
    // whether the rings' read offsets stand at record boundaries; nullopt: nothing read since the probe started
    std::optional<bool>      boundary_{};
    std::list<Place>         places_{};
    std::optional<Profiling> profiling_{};
    std::uint32_t            runs_{};
    std::optional<Flashing>  flashing_{};
    // the first look at a core held in a reset (heldInReset)
    std::optional<Clock::time_point> heldSince_{};
    SessionChange flashTold_{};   // how the others were told the last flashing ended
    // stopReading(): the control channels take nothing more
    bool readsNothing_{};
    // the asking client's answers not read whole, as its request came
    std::size_t               unread_{};
    std::chrono::microseconds waitedInAll_{};   // by every wait so far
    std::chrono::microseconds
      answerHeld_{};   // the answer being made is its client's this much later
};

}   // namespace uc_log_test_probe
