#pragma once

// The wait for a control block that does not come: why it does not. A core held in a reset runs nothing, and its memory
// may answer all the same - "the target runs something else (its boot ROM?)" sent whoever read it to the firmware.
// Included only by RttReaderImpl.hpp.

#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/CortexM.hpp"

#include <chrono>

namespace uc_log::printer::reader {

/// Asked at every turn of one wait. S_RESET_ST is cleared by the look that reads it and set again only while the core is
/// in a reset (or by another one): set at every look, `looks` in a row, the core does not come out of it. (A Kvasir
/// probe shows one reset once, and again at every look when it lasts: Access in probe/Wire.hpp.)
class HeldCore {
public:
    using Clock = uc_log::printer::Clock;

    /// A boot that comes as it should is there before the first look: those looks take no reset from the session behind
    /// the wait, which sees one by the same flag.
    static constexpr std::chrono::milliseconds lookAfter{1000};
    static constexpr std::chrono::milliseconds lookEvery{100};
    static constexpr unsigned looks{6};   // (the first one's flag may be the reset waited behind)

    /// True once: the core is held.
    template<typename TransportT>
    bool found(TransportT& jlink) {
        auto const now = Clock::now();
        if(now < nextLook_ || said_) { return false; }
        nextLook_ = now + lookEvery;
        // (a read that fails says nothing of a reset: a target that does not answer is said elsewhere)
        auto const dhcsr = tryReadWord(jlink, cortex_m::dhcsr);
        seen_            = dhcsr && (*dhcsr & cortex_m::dhcsrResetSt) != 0 ? seen_ + 1 : 0;
        said_            = seen_ == looks;
        return said_;
    }

private:
    Clock::time_point nextLook_{Clock::now() + lookAfter};
    unsigned          seen_{};
    bool              said_{};
};

}   // namespace uc_log::printer::reader
