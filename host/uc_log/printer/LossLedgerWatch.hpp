#pragma once

// The ledger of a LossPolicy::Counted firmware (::lossLedger in the map): read every 2 s, it tells of a ring that
// dropped records and has written nothing since (printer/TargetLoss.hpp). A rebuilt map is a new snapshot: the ledger
// is looked up again and the watch starts over - not where the facts of the build that runs are held (MapFacts::hold).
// While the target runs another image than the build's, or none (a boot ROM), the ledger's address holds whatever RAM
// does: what is read there counts only with the signs of the running image read behind it (printer/RunningImage.hpp),
// and while the firmware check says another image it is not read. The watch starts over once the build's runs.

#include "uc_log/detail/Lifetimebound.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/CortexM.hpp"
#include "uc_log/printer/Le32.hpp"
#include "uc_log/printer/MapFacts.hpp"
#include "uc_log/printer/MessageLog.hpp"
#include "uc_log/printer/RunningImage.hpp"
#include "uc_log/printer/TargetLoss.hpp"
#include "uc_log/printer/TargetOp.hpp"
#include "uc_log/printer/TargetPort.hpp"

#include <chrono>
#include <cstddef>
#include <fmt/format.h>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

namespace uc_log::printer {

class LossLedgerWatch {
public:
    using Clock = printer::Clock;

    static constexpr std::chrono::milliseconds period{2000};
    /// How many looks the hex file of the build is waited for, where the map names a build id: a link and its hex file
    /// take less.
    static constexpr int looksForHex{5};

    /// `counted`: whether the firmware counts its lost records (its map has one ledger), after every map change.
    /// `buildId`: the hex file's. `otherImage`: whether the firmware check says that the target runs another image.
    LossLedgerWatch(printer::MapFacts& mapFacts       UC_LOG_LIFETIMEBOUND,
                    TargetPort& target                UC_LOG_LIFETIMEBOUND,
                    printer::TargetLoss& targetLoss   UC_LOG_LIFETIMEBOUND,
                    std::mutex& targetLossMutex       UC_LOG_LIFETIMEBOUND,
                    MessageLog& messages              UC_LOG_LIFETIMEBOUND,
                    std::function<void(bool)> counted UC_LOG_LIFETIMEBOUND,
                    printer::HexBuildId& buildId      UC_LOG_LIFETIMEBOUND,
                    std::function<bool()> otherImage  UC_LOG_LIFETIMEBOUND)
      : mapFacts_{mapFacts}
      , target_{target}
      , targetLoss_{targetLoss}
      , targetLossMutex_{targetLossMutex}
      , messages_{messages}
      , counted_{std::move(counted)}
      , buildId_{buildId}
      , otherImage_{std::move(otherImage)} {}

    LossLedgerWatch(LossLedgerWatch const&)            = delete;
    LossLedgerWatch& operator=(LossLedgerWatch const&) = delete;

private:
    void run(std::stop_token const& stop) {
        std::shared_ptr<printer::MapFacts::Facts const> seen;
        std::optional<printer::LedgerPlace>             ledger;
        bool                                            wasOther{};
        while(!stop.stop_requested()) {
            // in steps: a stop is seen within 100 ms
            for(int i = 0; i != 20 && !stop.stop_requested(); ++i) {
                Clock::sleep_for(period / 20);
            }
            if(stop.stop_requested()) { return; }
            if(auto const facts = mapFacts_.get(); facts != seen) {
                seen        = facts;
                ledger      = facts->ledger;
                withoutHex_ = 0;
                if(facts->ledgers > 1) {
                    messages_.error(
                      fmt::format("{} ::lossLedger symbols in the map (two counting log "
                                  "backends?): reading none",
                                  facts->ledgers));
                }
                if(counted_) { counted_(ledger.has_value()); }
                std::scoped_lock<std::mutex> const lock{targetLossMutex_};
                targetLoss_.clearWatch();
            }
            if(!ledger) { continue; }
            if(otherImage_ && otherImage_()) {
                wasOther = true;
                continue;
            }
            auto const raw = ledgerOfBuild(*ledger, *seen);
            if(!raw) { continue; }
            if(raw->empty()) {   // another image's RAM, or no image's
                wasOther = true;
                continue;
            }
            if(std::exchange(wasOther, false)) {
                std::scoped_lock<std::mutex> const lock{targetLossMutex_};
                targetLoss_.clearWatch();
            }
            auto const               rings = printer::decodeLossLedger(*raw);
            std::vector<std::string> said;
            {
                std::scoped_lock<std::mutex> const lock{targetLossMutex_};
                said = targetLoss_.ledger(rings, Clock::now());
            }
            for(auto const& m : said) { messages_.error(m); }
        }
    }

    // The ledger's bytes and, behind them, what says whose they are. nullopt: not read; empty: not the build's.
    std::optional<std::vector<std::byte>> ledgerOfBuild(printer::LedgerPlace const&     ledger,
                                                        printer::MapFacts::Facts const& facts) {
        auto const& places = facts.places;
        // held facts know their build's; the hex file may be another build's by now
        auto expected = facts.id;
        if(places.buildId && !expected) { expected = buildId_.get(places.buildId->note); }
        // The map says where the note is, and the hex file has none there or was written before the map: a rebuild wrote
        // one of the two so far - and the build before, which the target may still run, has its ledger elsewhere. A hex
        // file that stays so is all there is: with its note, or by the vector table alone.
        if(places.buildId && !facts.id && (!expected || buildId_.olderThan(facts.written))
           && withoutHex_ != looksForHex)
        {
            ++withoutHex_;
            return std::nullopt;
        }
        std::vector<printer::TargetOp> reads{
          printer::target_op::Read{ledger.address, ledger.size}
        };
        if(places.vectors) { reads.emplace_back(printer::target_op::Read{cortex_m::vtor, 4}); }
        if(places.buildId) {
            reads.emplace_back(
              printer::target_op::Read{places.buildId->bootWords, printer::bootWordsBytes});
        }
        auto result = target_.accessTarget(reads, TargetPort::defaultTimeout);
        if(!result || result->size() != reads.size()) { return std::nullopt; }
        auto const vtor
          = places.vectors ? std::optional{printer::le32((*result)[1])} : std::nullopt;
        if(!printer::runsBuild(places, expected, vtor, result->back())) {
            return std::vector<std::byte>{};
        }
        return std::move(result->front());
    }

    printer::MapFacts&        mapFacts_;
    TargetPort&               target_;
    printer::TargetLoss&      targetLoss_;
    std::mutex&               targetLossMutex_;
    MessageLog&               messages_;
    std::function<void(bool)> counted_;
    printer::HexBuildId&      buildId_;
    std::function<bool()>     otherImage_;
    int                       withoutHex_{};   // looks since the map changed (the thread's)
    // last: stopped and joined before the members it uses go
    Clock::Thread thread_{[this](std::stop_token const& stop) { run(stop); }};
};

}   // namespace uc_log::printer
