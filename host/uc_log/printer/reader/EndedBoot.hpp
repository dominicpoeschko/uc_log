#pragma once

// The wait behind a reset looks for a block of another RTT epoch than the boot the log was in: the old boot's block and
// epoch stay in RAM while a boot ROM runs. That boot is not always the old one. The core's reset flag can be taken in a
// pass when the boot behind the reset is complete already - its block and its epoch are the ones the session has read
// since -, and then no other epoch comes for as long as the image runs: the log stayed quiet until the printer was
// started again. So the wait ends on a second sign as well: that boot runs. Included only by RttReaderImpl.hpp.

#include "uc_log/detail/RttEpoch.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/CortexM.hpp"
#include "uc_log/printer/Le32.hpp"
#include "uc_log/printer/RttBlockInfo.hpp"
#include "uc_log/printer/RttControlBlock.hpp"
#include "uc_log/printer/RunningImage.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <vector>

namespace uc_log::printer::reader {

/// Asked at every look of one wait whose block is there with the ended boot's epoch.
class EndedBoot {
public:
    using Clock = uc_log::printer::Clock;

    /// How long the core has to run on the image's vector table with the epoch unchanged. A reset clears VTOR and the
    /// image's start sets it again, a moment before it makes the epoch odd (detail/RttEpoch.hpp): a core that runs on the
    /// table for this long with an even epoch is in a boot that is through its start - the epoch is its own. One halted
    /// or in lockup is not: a boot that faulted in front of its epoch stands in the same table's handler, and the wait's
    /// health check frees it.
    static constexpr std::chrono::milliseconds runsFor{1000};

    /// Whether the boot of `epoch`, the word at `epochAt`, runs. It moved an up ring's write offset since the look before
    /// (the target owns it, and only a running image writes one) and the epoch stands behind that look too - a boot's
    /// init sets the offsets back -, or the core has run on its image's vector table for `runsFor`: the sign of an image
    /// that logs nothing, or one whose rings are full - nobody reads them in the wait. `vectors`: the build's tables
    /// (ImageSource::vectorTables); nullopt: only the write offsets tell.
    template<typename TransportT>
    bool runs(TransportT&                        jlink,
              RttBlockInfo const&                block,
              std::uint32_t                      epochAt,
              std::uint32_t                      epoch,
              std::optional<VectorTables> const& vectors) {
        if(!uc_log::Detail::epochBlockIsReady(
             epoch)) {   // a boot in its start: the next epoch is its own
            written_.clear();
            inUseSince_.reset();
            return false;
        }
        auto       written = writeOffsets(jlink, block);
        bool const wrote   = !written.empty() && !written_.empty() && written != written_;
        written_           = std::move(written);
        if(wrote) { return tryReadWord(jlink, epochAt) == epoch; }
        // (one in RAM: no reset leaves it, an image put it there - this one's copy, its epoch says)
        auto const table = tableInUse(tryReadWord(jlink, cortex_m::vtor), vectors);
        if((table != TableInUse::ours && table != TableInUse::inRam) || !coreRuns(jlink)) {
            inUseSince_.reset();
            return false;
        }
        auto const now = Clock::now();
        if(!inUseSince_) { inUseSince_ = now; }
        return now - *inUseSince_ >= runsFor;
    }

private:
    // Neither halted nor in lockup, and not reset since the look before. That last one is what tells of a reset where the
    // image's table is at VTOR's reset value: VTOR reads the same behind it. Out of the reset the core goes into that
    // very image (Armv6-M ARM DDI 0419E B1.5.5, TakeReset: the table at VTOR = 0), no boot ROM runs in front of it.
    // (S_RESET_ST goes with the read: what the wait's end is behind is no reset of the next session.)
    template<typename TransportT>
    static bool coreRuns(TransportT& jlink) {
        auto const dhcsr = tryReadWord(jlink, cortex_m::dhcsr);
        return dhcsr
            && (*dhcsr & (cortex_m::dhcsrHalt | cortex_m::dhcsrLockup | cortex_m::dhcsrResetSt))
                 == 0;
    }

    // the write offset of every up ring; empty: not read
    template<typename TransportT>
    static std::vector<std::uint32_t> writeOffsets(TransportT&         jlink,
                                                   RttBlockInfo const& block) {
        std::vector<std::byte> raw(rtt_block::bytesFor(block.totalBuffers));
        try {
            jlink.readMemory(block.address, raw);
        } catch(std::exception const&) { return {}; }
        rtt_block::View const      view{raw};
        std::vector<std::uint32_t> offsets(
          std::min<std::size_t>(view.numUp(), view.descriptorsRead()));
        for(std::size_t i = 0; i != offsets.size(); ++i) {
            offsets[i] = view.descriptor(i).writeOffset;
        }
        return offsets;
    }

    std::vector<std::uint32_t> written_;   // at the look before
    std::optional<Clock::time_point>
      inUseSince_;   // the core on the image's table, without a break
};

}   // namespace uc_log::printer::reader
