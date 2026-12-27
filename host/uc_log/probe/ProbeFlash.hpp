#pragma once
// What the printer writes into a target's flash through a Kvasir debug probe (uc_log/probe/Wire.hpp: FlashBegin to
// FlashEnd): the build's Intel HEX image, laid onto the sectors of the chip's flash as the probe names them
// (FlashBegun), and those onto its units (FlashBegun::block). A sector the image touches is sent whole: what the image
// does not cover of it is 0xFF, the erased state, and its old bytes there are gone. A sector the image does not touch
// is never sent; the probe erases it only where it proved it blank.
//
// The order (Wire.hpp, FlashBegin), every step pipelined - requests sent without waiting for the answers in front:
// - a FlashPlan for every unit, all of them first: the probe answers which sectors differ (by CRC-32) and how it
//   erases them. If any sector is wanted, the image's first sector (its lowest) is wanted too;
// - the FlashData of every wanted sector but the first, unit by unit in rising order, of at most FlashBegun::slots
//   units whose stages in the target's RAM are not free again - known from the FlashSync answers (`pending`) - and
//   without waiting for the answers otherwise. A sector the probe got corrupt is sent once more, once; any other
//   refusal ends the sending;
// - FlashSync until nothing is pending, or until FlashBegun::patience passed without progress;
// - a FlashVerify of every unit, the target's SHA-256 of the flash against this program's of the image (the first
//   sector left out of its unit's); a unit refused (the flash does not hold it) is planned, sent, synced and verified
//   again, twice at most;
// - the first sector's FlashData, FlashSync and its own FlashVerify: a flashing cut before leaves no first sector;
// - FlashEnd, asked again while it answers `pending` - always, behind any failure too, unless the connection is gone
//   (the probe ends the flashing itself then).
// Every wait is on the printer's clock (a test's VirtualTime), bounded by the probe's patience: a request taken, an
// answer, a run of FlashSyncs that shows no progress.
#include "uc_log/detail/Lifetimebound.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/HexImage.hpp"
#include "uc_log/probe/Client.hpp"
#include "uc_log/probe/HostWire.hpp"

#include <algorithm>
#include <boost/hash2/sha2.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <expected>
#include <fmt/format.h>
#include <fstream>
#include <functional>
#include <map>
#include <mp-units/systems/si.h>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uc_log::probe {

/// Choices about a flashing that are this program's alone, each one switch here. The two both ends share (whether a
/// flashing that finds nothing to write writes its first sector, whether a failed one lets the target run) are
/// Wire.hpp's: flashFirstSectorAlways, flashRunsAfterFailure.
namespace FlashChoice {
    /// An image with bytes at or beyond the flash's size (FlashBegun::size, where the probe knows one) is refused
    /// before anything is written. False: it is sent, and the probe refuses its units there.
    inline constexpr bool refuseBeyondSize{true};
}   // namespace FlashChoice

/// The image in `hexFile`. An error: the file cannot be read, is no Intel HEX, or has no byte to write.
inline std::expected<std::vector<uc_log::printer::HexSegment>,
                     std::string>
readImage(std::string const& hexFile) {
    std::ifstream in{hexFile};
    if(!in) { return std::unexpected{fmt::format("cannot open {:?}", hexFile)}; }
    auto image = uc_log::printer::parseIntelHex(in);
    if(!image) { return std::unexpected{fmt::format("{}: {}", hexFile, image.error())}; }
    if(std::ranges::all_of(*image, [](auto const& segment) { return segment.data.empty(); })) {
        return std::unexpected{fmt::format("{}: no byte to write in it", hexFile)};
    }
    return image;
}

/// Where a chip's flash begins and how it is divided into sectors, as the probe told it (FlashBegun).
struct FlashGeometry {
    std::uint32_t base{};
    std::uint32_t sector{};
};

/// The sectors an image touches, by their address, in rising order; each one whole.
using FlashSectors = std::map<std::uint32_t, std::vector<std::byte>>;

/// `image` laid onto the sectors of `flash`. An error, before anything is written: a sector FlashData cannot carry, a
/// byte of the image below the flash.
inline std::expected<FlashSectors,
                     std::string>
sectorsOf(std::span<uc_log::printer::HexSegment const> image,
          FlashGeometry const&                         flash) {
    if(flash.sector == 0 || flash.sector > Limit::flashData) {
        return std::unexpected{
          fmt::format("the probe's flash has sectors of {} bytes, and a FlashData carries {}",
                      flash.sector,
                      Limit::flashData)};
    }
    std::uint64_t const begin = flash.base;
    FlashSectors        sectors;
    for(auto const& segment : image) {
        if(segment.data.empty()) { continue; }
        std::uint64_t const first = segment.address;
        if(first < begin) {
            return std::unexpected{fmt::format(
              "the image has {} bytes at {:#010x}, below the target's flash (from {:#010x})",
              segment.data.size(),
              segment.address,
              begin)};
        }
        for(std::size_t done = 0; done != segment.data.size();) {
            std::uint64_t const at     = first + done;
            std::uint64_t const start  = begin + ((at - begin) / flash.sector) * flash.sector;
            auto const          within = static_cast<std::size_t>(at - start);
            auto&               bytes  = sectors[static_cast<std::uint32_t>(start)];
            if(bytes.empty()) { bytes.assign(flash.sector, std::byte{0xFF}); }
            auto const n = std::min(std::size_t{flash.sector} - within, segment.data.size() - done);
            std::copy_n(segment.data.begin() + static_cast<std::ptrdiff_t>(done),
                        n,
                        bytes.begin() + static_cast<std::ptrdiff_t>(within));
            done += n;
        }
    }
    return sectors;
}

/// One unit of an image (FlashBegun::block): bit n of `present` is its sector n.
struct FlashUnit {
    std::uint32_t address{};
    std::uint16_t present{};
};

/// The units `sectors` fall into, in rising order. An error, before anything is written: units the wire cannot
/// carry, a sector at or beyond the flash's size where the probe knows one (FlashChoice::refuseBeyondSize).
inline std::expected<std::vector<FlashUnit>,
                     std::string>
unitsOf(FlashSectors const&         sectors,
        HostWire::FlashBegun const& begun) {
    if(begun.sector == 0 || begun.block == 0 || begun.block % begun.sector != 0
       || begun.block / begun.sector > Limit::unitSectors)
    {
        return std::unexpected{
          fmt::format("the probe's flash has units of {} bytes in sectors of {}: a FlashPlan names "
                      "{} sectors at most",
                      begun.block,
                      begun.sector,
                      Limit::unitSectors)};
    }
    std::uint64_t const    end = std::uint64_t{begun.base} + begun.size;
    std::vector<FlashUnit> units;
    for(auto const& [address, bytes] : sectors) {
        if(FlashChoice::refuseBeyondSize && begun.size != 0
           && address + std::uint64_t{bytes.size()} > end)
        {
            return std::unexpected{fmt::format(
              "the image has bytes at {:#010x}, beyond the flash's {} bytes from {:#010x}",
              address,
              begun.size,
              begun.base)};
        }
        auto const unit  = begun.base + ((address - begun.base) / begun.block) * begun.block;
        auto const index = (address - unit) / begun.sector;
        if(units.empty() || units.back().address != unit) {
            units.push_back(FlashUnit{.address = unit, .present = 0});
        }
        units.back().present = static_cast<std::uint16_t>(units.back().present | (1U << index));
    }
    return units;
}

/// SHA-256 (FIPS 180-4) of `bytes`, as Wire.hpp's Sha256Sum carries it; Boost.Hash2's sha2_256.
inline Sha256Sum sha256Of(std::span<std::byte const> bytes) {
    boost::hash2::sha2_256 sha;
    sha.update(bytes.data(), bytes.size());
    auto const digest = sha.result();
    Sha256Sum  sum{};
    std::copy_n(digest.data(), sum.size(), sum.begin());
    return sum;
}

/// What a flashing did, as far as it got.
struct FlashOutcome {
    HostWire::FlashBegun                begun{};
    std::optional<HostWire::FlashEnded> ended{};   // nullopt: no FlashEnd was answered
    std::optional<std::string> failure{};      // nullopt: every unit and the first sector verified
    std::uint32_t              sent{};         // FlashData sent, again included
    std::uint32_t              sentAgain{};    // of them: a sector the probe got corrupt
    std::uint32_t              unitsAgain{};   // units planned, sent and verified again
    std::uint32_t refusedBehind{};   // requests behind a failure refused while they were settled
};

/// The wait for a target's flash part that is busy with work it was given before (an erase the firmware had started):
/// the probe refuses a FlashBegin then with Failure::flashBusy (another client's flashing is Failure::busy, and a wait
/// of its own: ProbeTransport's).
class PartWait {
public:
    using Clock = uc_log::printer::Clock;

    /// How long a busy part is waited for, and the pause between two FlashBegins: each one refused has reset the target.
    static constexpr std::chrono::milliseconds most{120'000};
    static constexpr std::chrono::milliseconds pause{250};

    explicit PartWait(std::function<void(std::string_view)> const& say UC_LOG_LIFETIMEBOUND)
      : say_{say} {}

    /// Behind a FlashBegin refused with `refused`: true - the part is busy, the pause is over, ask again; false -
    /// another reason, and a busy part met behind it is a wait of its own (another client's flashing in between has
    /// given the part new work). Said once a wait. Throws when the part has been busy for `most`.
    bool goesOn(Refused const& refused) {
        if(refused.why != Failure::flashBusy) {
            since_.reset();
            return false;
        }
        auto const now = Clock::now();
        if(!since_) {
            since_ = now;
            say_(
              fmt::format("the target's flash part is busy with work it was given before (an erase "
                          "or a program): waiting for it, {} s at most",
                          std::chrono::duration_cast<std::chrono::seconds>(most).count()));
        }
        if(now - *since_ >= most) {
            throw std::runtime_error{
              fmt::format("not flashed: the target's flash part stays busy, for {} s now",
                          std::chrono::duration_cast<std::chrono::seconds>(now - *since_).count())};
        }
        Clock::sleep_for(pause);
        return true;
    }

    /// The FlashBegin was answered.
    void ready() const {
        if(!since_) { return; }
        say_(fmt::format(
          "the flash part is ready after {} ms",
          std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - *since_).count()));
    }

private:
    std::function<void(std::string_view)> const& say_;
    std::optional<Clock::time_point>             since_{};
};

/// One flashing on `client` behind its FlashBegin (`begun`), from the plans to the FlashEnd.
class FlashRun {
public:
    using W     = HostWire;
    using Clock = uc_log::printer::Clock;

    /// How often a unit whose FlashVerify was refused (flash) is planned, sent and verified again.
    static constexpr unsigned unitAgainMost{2};
    /// How often FlashVerifys refused busy (something stored is not programmed yet) are synced and asked again.
    static constexpr unsigned verifyBusyMost{3};
    /// Between two FlashEnds answered `pending`: the call that runs is the probe's to end.
    static constexpr std::chrono::milliseconds endPause{10};

    FlashRun(Client& client       UC_LOG_LIFETIMEBOUND,
             W::FlashBegun const& begun)
      : client_{client}
      , begun_{begun}
      , patience_{std::chrono::duration_cast<std::chrono::milliseconds>(begun.patience)} {}

    /// The whole flashing of `image`. Throws LinkError when the connection is gone (no FlashEnd then: the probe ends
    /// the flashing itself); every other failure is the outcome's, behind the FlashEnd.
    FlashOutcome run(std::span<uc_log::printer::HexSegment const> image) {
        outcome_.begun = begun_;
        try {
            write(image);
        } catch(LinkError const&) { throw; } catch(std::exception const& e) {
            outcome_.failure = e.what();
            settle();
            if(outcome_.refusedBehind != 0) {
                *outcome_.failure += fmt::format(" ({} request{} behind it refused too)",
                                                 outcome_.refusedBehind,
                                                 outcome_.refusedBehind == 1 ? "" : "s");
            }
        }
        W::FlashEnded ended{};
        try {
            ended = end(!outcome_.failure || !flashRunsAfterFailure);
        } catch(Refused const& e) {
            // a FlashEnd refused as a bad request: the probe has no flashing of this client any more - a reset by
            // the line ends one, whoever asked for it (Service.hpp endFlashingForLine), and the line reset the chip
            if(e.why != Failure::badRequest) { throw; }
            std::string const why{
              "the probe had no flashing any more: a reset by the line ended it (this "
              "client's or another's)"};
            outcome_.failure
              = outcome_.failure ? fmt::format("{}; {}", *outcome_.failure, why) : why;
            return outcome_;
        }
        if(!outcome_.failure && ended.fault) {
            outcome_.failure = fmt::format("the probe ended the flashing with a fault at {:#010x}",
                                           ended.fault->address);
        }
        outcome_.ended = ended;
        return outcome_;
    }

private:
    enum class Kind : std::uint8_t { plan, data, sync, verify };

    // a request sent and not answered yet, in the order sent
    struct Outstanding {
        std::uint32_t tag{};
        Kind          kind{};
        std::uint32_t address{};   // the sector, or the unit
        std::uint16_t present{};   // verify
        bool          again{};     // data: a corrupt one sent again
    };

    struct Failed : std::runtime_error {
        using std::runtime_error::runtime_error;
    };

    void write(std::span<uc_log::printer::HexSegment const> image) {
        auto laid = sectorsOf(image, FlashGeometry{.base = begun_.base, .sector = begun_.sector});
        if(!laid) { throw Failed{fmt::format("not flashed: {}", laid.error())}; }
        sectors_   = std::move(*laid);
        auto units = unitsOf(sectors_, begun_);
        if(!units) { throw Failed{fmt::format("not flashed: {}", units.error())}; }
        units_ = std::move(*units);
        if(units_.empty()) { throw Failed{"not flashed: no sector to write"}; }
        if(begun_.slots == 0) {
            throw Failed{"not flashed: the probe stages no unit (FlashBegun::slots 0)"};
        }
        first_ = sectors_.begin()->first;

        plan();
        lastProgress_ = Clock::now();
        for(std::size_t u = 0; u != units_.size(); ++u) {
            auto const wanted = static_cast<std::uint16_t>(wanted_[u] & ~firstBit(units_[u]));
            if(wanted == 0) { continue; }
            while(begunUnits_ - doneUnits_ >= begun_.slots) { syncStep(); }
            ++begunUnits_;
            sendUnit(units_[u], wanted);
        }
        syncUntilIdle();
        verifyUnits();
        commitFirst();
    }

    // FlashPlan of every unit, then their answers.
    void plan() {
        for(auto const& unit : units_) {
            send(planOf(unit, unit.present), Kind::plan, unit.address);
        }
        wanted_.clear();
        for(auto const& unit : units_) { wanted_.push_back(receivePlan(unit)); }
        bool const any = std::ranges::any_of(wanted_, [](std::uint16_t w) { return w != 0; });
        firstWanted_   = any || flashFirstSectorAlways;
    }

    std::uint16_t receivePlan(FlashUnit const& unit) {
        auto const front = outstanding_.front();
        outstanding_.pop_front();
        W::FlashPlanned planned{};
        try {
            planned = client_.receive<W::FlashPlan>(front.tag, patience_);
        } catch(Refused const& e) {
            // a part without a row: the probe refuses a unit its size is not proven to reach (Wire.hpp FlashPlan)
            if(e.why != Failure::badRequest
               || (begun_.sizeFrom != FlashSizeFrom::unknown
                   && begun_.sizeFrom != FlashSizeFrom::proven))
            {
                throw;
            }
            throw Failed{
              fmt::format("the flash part {:02x} {:02x} {:02x} has no row and its size is not "
                          "proven to reach the unit at "
                          "{:#010x} ({})",
                          begun_.jedec[0],
                          begun_.jedec[1],
                          begun_.jedec[2],
                          unit.address,
                          e.what())};
        }
        if((planned.wanted & ~unit.present) != 0) {
            throw Failed{
              fmt::format("the probe wants sectors of the unit at {:#010x} the image does not have",
                          unit.address)};
        }
        return planned.wanted;
    }

    [[nodiscard]] W::FlashPlan planOf(FlashUnit const& unit,
                                      std::uint16_t    present) const {
        W::FlashPlan request{.address = unit.address, .present = present, .crcs = {}};
        for(unsigned n = 0; n != Limit::unitSectors; ++n) {
            if(((std::uint32_t{present} >> n) & 1U) != 0) {
                request.crcs.push_back(
                  uc_log::printer::crc32(sector(unit.address + n * begun_.sector)));
            }
        }
        return request;
    }

    [[nodiscard]] std::span<std::byte const>
    sector(std::uint32_t address) const UC_LOG_LIFETIMEBOUND {
        return sectors_.at(address);
    }

    // the image's first sector's bit in `unit`, 0 where it is not in it
    [[nodiscard]] std::uint16_t firstBit(FlashUnit const& unit) const {
        if(first_ < unit.address || first_ - unit.address >= begun_.block) { return 0; }
        return static_cast<std::uint16_t>(1U << ((first_ - unit.address) / begun_.sector));
    }

    void sendUnit(FlashUnit const& unit,
                  std::uint16_t    wanted) {
        for(unsigned n = 0; n != Limit::unitSectors; ++n) {
            if(((std::uint32_t{wanted} >> n) & 1U) != 0) {
                sendData(unit.address + n * begun_.sector, false);
            }
        }
    }

    void sendData(std::uint32_t address,
                  bool          again) {
        auto const   bytes = sector(address);
        W::FlashData request{.address = address, .crc = uc_log::printer::crc32(bytes), .data = {}};
        request.data.assign(bytes.begin(), bytes.end());
        send(request, Kind::data, address, 0, again);
        ++outcome_.sent;
        if(again) { ++outcome_.sentAgain; }
    }

    template<typename Request>
    void send(Request const& request,
              Kind           kind,
              std::uint32_t  address,
              std::uint16_t  present = 0,
              bool           again   = false) {
        auto const tag = client_.send(request, patience_);
        outstanding_.push_back(Outstanding{.tag     = tag,
                                           .kind    = kind,
                                           .address = address,
                                           .present = present,
                                           .again   = again});
    }

    // The answer in front, taken as its kind says; a FlashSync's: its `pending`.
    std::optional<std::uint8_t> receiveFront() {
        auto const front = outstanding_.front();
        outstanding_.pop_front();
        switch(front.kind) {
        case Kind::plan:
            // plans are taken where they are asked (receivePlan): none stands in front of another kind
            throw std::logic_error{"a FlashPlan's answer not taken where it was asked"};
        case Kind::data:
            try {
                static_cast<void>(client_.receive<W::FlashData>(front.tag, patience_));
                lastProgress_ = Clock::now();
            } catch(Refused const& e) {
                if(e.why != Failure::corrupt) {
                    throw Failed{
                      fmt::format("the sector at {:#010x}: {}", front.address, e.what())};
                }
                if(front.again) {
                    throw Failed{fmt::format(
                      "the sector at {:#010x} did not arrive whole in the target's RAM, twice",
                      front.address)};
                }
                sendData(front.address, true);
            }
            return std::nullopt;
        case Kind::sync: return client_.receive<W::FlashSync>(front.tag, patience_).pending;
        case Kind::verify:
            try {
                static_cast<void>(client_.receive<W::FlashVerify>(front.tag, patience_));
            } catch(Refused const& e) {
                auto const unit = FlashUnit{.address = front.address, .present = front.present};
                if(e.why == Failure::flash) {
                    refusedUnits_.push_back(unit);
                } else if(e.why == Failure::busy) {
                    busyUnits_.push_back(unit);
                } else {
                    throw Failed{
                      fmt::format("verifying the unit at {:#010x}: {}", front.address, e.what())};
                }
            }
            return std::nullopt;
        }
        return std::nullopt;
    }

    // One FlashSync behind what is sent, its answer and every one in front of it: how many units are done from there.
    std::uint8_t syncStep() {
        auto const begun = begunUnits_;
        send(W::FlashSync{}, Kind::sync, 0);
        std::optional<std::uint8_t> pending;
        while(!pending) { pending = receiveFront(); }
        auto const now = Clock::now();
        if(!lastPending_ || *pending < *lastPending_) { lastProgress_ = now; }
        lastPending_ = pending;
        doneUnits_   = std::max(doneUnits_, begun - std::min<std::size_t>(*pending, begun));
        if(*pending != 0 && now - lastProgress_ >= patience_) {
            throw Failed{fmt::format("the probe's flashing made no progress for {} ms ({} pending)",
                                     patience_.count(),
                                     *pending)};
        }
        return *pending;
    }

    void syncUntilIdle() {
        lastPending_.reset();
        lastProgress_ = Clock::now();
        while(syncStep() != 0) {}
    }

    // what is outstanding answered, whatever the answers: in front of the FlashEnd after a failure
    void settle() {
        while(!outstanding_.empty()) {
            auto const front = outstanding_.front();
            outstanding_.pop_front();
            try {
                switch(front.kind) {
                case Kind::plan:
                    static_cast<void>(client_.receive<W::FlashPlan>(front.tag, patience_));
                    break;
                case Kind::data:
                    static_cast<void>(client_.receive<W::FlashData>(front.tag, patience_));
                    break;
                case Kind::sync:
                    static_cast<void>(client_.receive<W::FlashSync>(front.tag, patience_));
                    break;
                case Kind::verify:
                    static_cast<void>(client_.receive<W::FlashVerify>(front.tag, patience_));
                    break;
                }
            } catch(Refused const&) { ++outcome_.refusedBehind; }
        }
    }

    [[nodiscard]] Sha256Sum sumOf(FlashUnit const& unit,
                                  std::uint16_t    present) const {
        std::vector<std::byte> bytes;
        for(unsigned n = 0; n != Limit::unitSectors; ++n) {
            if(((std::uint32_t{present} >> n) & 1U) != 0) {
                auto const s = sector(unit.address + n * begun_.sector);
                bytes.insert(bytes.end(), s.begin(), s.end());
            }
        }
        return sha256Of(bytes);
    }

    void sendVerify(FlashUnit const& unit) {
        send(W::FlashVerify{.address = unit.address,
                            .present = unit.present,
                            .sha256  = sumOf(unit, unit.present)},
             Kind::verify,
             unit.address,
             unit.present);
    }

    void receiveAll() {
        while(!outstanding_.empty()) { static_cast<void>(receiveFront()); }
    }

    // Every unit's FlashVerify (the first sector left out), pipelined; the ones refused busy asked again behind a
    // sync, the ones the flash does not hold written again.
    void verifyUnits() {
        std::vector<FlashUnit> asked;
        for(auto const& unit : units_) {
            auto const present = static_cast<std::uint16_t>(unit.present & ~firstBit(unit));
            if(present != 0) {
                asked.push_back(FlashUnit{.address = unit.address, .present = present});
            }
        }
        for(unsigned tries = 0;; ++tries) {
            for(auto const& unit : asked) { sendVerify(unit); }
            receiveAll();
            if(busyUnits_.empty()) { break; }
            if(tries == verifyBusyMost) {
                throw Failed{fmt::format(
                  "the probe did not take the FlashVerify of the unit at {:#010x}: busy",
                  busyUnits_.front().address)};
            }
            asked = std::exchange(busyUnits_, {});
            syncUntilIdle();
        }
        auto const refused = std::exchange(refusedUnits_, {});
        for(auto const& unit : refused) { writeAgain(unit); }
    }

    // A unit the flash did not hold: its plan, its wanted sectors, a sync and its FlashVerify again, unitAgainMost
    // times at most. Planned again, it makes the image's first sector wanted where it holds that sector or wants any
    // (the probe erases it then, as at the end of the planning): sent before its own FlashVerify.
    void writeAgain(FlashUnit const& unit) {
        for(unsigned again = 0; again != unitAgainMost; ++again) {
            ++outcome_.unitsAgain;
            send(planOf(unit, unit.present), Kind::plan, unit.address);
            auto const wanted = receivePlan(unit);
            if(wanted != 0 || firstBit(unit) != 0) { firstWanted_ = true; }
            sendUnit(unit, wanted);
            syncUntilIdle();
            sendVerify(unit);
            receiveAll();
            if(!busyUnits_.empty()) {
                throw Failed{fmt::format(
                  "the probe did not take the FlashVerify of the unit at {:#010x}: busy",
                  unit.address)};
            }
            if(refusedUnits_.empty()) { return; }
            refusedUnits_.clear();
        }
        throw Failed{fmt::format(
          "the flash does not hold the unit at {:#010x}: written {} times, its SHA-256 differs",
          unit.address,
          unitAgainMost + 1)};
    }

    // The image's first sector, last: sent (where it is wanted), synced, verified on its own.
    void commitFirst() {
        auto const first
          = FlashUnit{.address = units_.front().address, .present = firstBit(units_.front())};
        if(firstWanted_) {
            sendData(first_, false);
            syncUntilIdle();
        }
        sendVerify(first);
        receiveAll();
        if(!busyUnits_.empty()) {
            throw Failed{fmt::format(
              "the probe did not take the FlashVerify of the first sector at {:#010x}: busy",
              first_)};
        }
        if(!refusedUnits_.empty()) {
            refusedUnits_.clear();
            writeAgain(first);
        }
    }

    // FlashEnd, asked again while a call still runs, for the probe's patience at most.
    W::FlashEnded end(bool halt) {
        auto const asked = Clock::now();
        while(true) {
            auto ended = client_.call(W::FlashEnd{.halt = halt}, patience_);
            if(!ended.pending) { return ended; }
            if(Clock::now() - asked >= patience_) {
                throw std::runtime_error{
                  fmt::format("the probe did not end the flashing within {} ms",
                              patience_.count())};
            }
            Clock::sleep_for(endPause);
        }
    }

    Client&                    client_;
    W::FlashBegun              begun_;
    std::chrono::milliseconds  patience_;
    FlashOutcome               outcome_{};
    FlashSectors               sectors_{};
    std::vector<FlashUnit>     units_{};
    std::vector<std::uint16_t> wanted_{};   // by unit, as planned
    std::uint32_t              first_{};    // the image's first sector
    bool                       firstWanted_{};
    std::deque<Outstanding>    outstanding_{};
    std::vector<FlashUnit>
      refusedUnits_{};   // FlashVerify refused (flash): the flash does not hold them
    std::vector<FlashUnit> busyUnits_{};    // FlashVerify refused busy: asked again behind a sync
    std::size_t            begunUnits_{};   // units whose sectors are sent
    std::size_t            doneUnits_{};    // of them programmed, as far as a FlashSync said
    std::optional<std::uint8_t> lastPending_{};
    Clock::time_point           lastProgress_{};
};

/// The one line that says what the flashing of `file` did in `took`, as the probe counted it (FlashEnded).
inline std::string flashedLine(std::string_view          file,
                               FlashOutcome const&       outcome,
                               std::chrono::milliseconds took) {
    auto const& begun = outcome.begun;
    auto const  ended = outcome.ended.value_or(HostWire::FlashEnded{});
    auto const  ms
      = [](Micros t) { return std::chrono::duration_cast<std::chrono::milliseconds>(t).count(); };
    auto const plural = [](std::uint32_t n) { return n == 1 ? "" : "s"; };
    auto const rung   = [](FlashRung r) {
        switch(r) {
        case FlashRung::asFound: return "as found";
        case FlashRung::rosc:    return "ROSC raised";
        case FlashRung::pll:     return "PLL";
        }
        return "?";
    };
    auto const mode = [](FlashReadMode m) {
        switch(m) {
        case FlashReadMode::read03h: return "03h";
        case FlashReadMode::fast0Bh: return "0Bh";
        case FlashReadMode::dualBBh: return "BBh";
        case FlashReadMode::quadEBh: return "EBh";
        }
        return "?";
    };
    auto line = fmt::format(
      "flashed {}: {} of {} sector{} programmed ({} block{} + {} {} + {} sector{} erased), the "
      "others held the "
      "image; SHA-256 of every unit computed by the target from the flash; clk_sys {:.1f} MHz "
      "({}), read mode {}{}, "
      "divisor {}",
      file,
      ended.programmed,
      ended.sectors,
      plural(ended.sectors),
      ended.erasedBlocks,
      plural(ended.erasedBlocks),
      ended.erasedHalves,
      ended.erasedHalves == 1 ? "half" : "halves",
      ended.erasedSectors,
      plural(ended.erasedSectors),
      static_cast<double>(begun.clkSys.numerical_value_in(mp_units::si::hertz)) / 1e6,
      rung(ended.rung),
      mode(begun.readMode),
      ended.readFellBack ? " (03h after a sum that differed)" : "",
      begun.divisor);
    if(begun.sizeFrom == FlashSizeFrom::unknown) {
        line += fmt::format("; flash part {:02X} {:02X} {:02X} without a row",
                            begun.jedec[0],
                            begun.jedec[1],
                            begun.jedec[2]);
    }
    if(outcome.unitsAgain != 0 || outcome.sentAgain != 0) {
        line += fmt::format("; {} unit{} written again, {} sector{} sent again",
                            outcome.unitsAgain,
                            plural(outcome.unitsAgain),
                            outcome.sentAgain,
                            plural(outcome.sentAgain));
    }
    if(!ended.control) { line += "; no unit of varied content: the read back had no control"; }
    line
      += fmt::format("; in {} ms (open {}, plan {}, erase {}, program {}, verify {}, chip idle {})",
                     took.count(),
                     ms(ended.times.open),
                     ms(ended.times.plan),
                     ms(ended.times.erase),
                     ms(ended.times.program),
                     ms(ended.times.verify),
                     ms(ended.times.chipIdle));
    return line;
}

}   // namespace uc_log::probe
