#pragma once

// One reset, told once. The printer knows a reset nobody announced by two signs: the core's reset flag
// (DHCSR.S_RESET_ST), which it asks of the target as it is now, and the RTT epoch, which changes in what it reads. A
// source that lags behind the target (a probe's stream with lines still kept in it) shows the second one late, in a
// later session than the one the flag ended: the boot change that session reads is the reset told before, not another
// one. This counts the resets told by the flag whose boot change has not been read yet. Used by the reader thread
// alone.

#include <cstdint>
#include <optional>

namespace uc_log::printer::reader {

class ToldResets {
public:
    using Epoch = std::optional<std::uint32_t>;

    /// A connection begins: the RTT epoch in the target's memory, read in front of the look that clears the reset
    /// flag. nullopt: the image has none, or it could not be read.
    constexpr void connected(Epoch live) {
        before_ = live_;
        live_   = live;
    }

    /// A session that reads the boot `reading` told a reset by the flag: the boot behind it may be read later (the
    /// next session reads another boot already where it was read by then).
    constexpr void told(Epoch reading) {
        settle(reading);
        if(reading) { ++ahead_; }
    }

    /// The same told as the session began, where the reset may be the one in front of the boot `reading` as well: it is
    /// behind it unless that boot is newer than the one connected() found.
    constexpr void toldAtBegin(Epoch reading) {
        if(!reading || !live_ || static_cast<std::int32_t>(*reading - *live_) > 0) { return; }
        told(reading);
    }

    /// The source read the end of the boot `read`: true where that is a reset told before.
    constexpr bool bootRead(Epoch read) {
        settle(read);
        if(ahead_ == 0) { return false; }
        --ahead_;
        from_.reset();   // the next session says which boot it reads
        return true;
    }

private:
    // What is still ahead of a session that reads the boot `reading`: nothing where the target came to that very boot
    // since the connection before (still in it, it has not set up the block of the boot behind the reset yet), one less
    // where a boot change went by between two sessions.
    constexpr void settle(Epoch reading) {
        if(!reading || (live_ == reading && live_ != before_)) {
            ahead_ = 0;
        } else if(from_ && from_ != reading && ahead_ != 0) {
            --ahead_;
        }
        from_ = reading;
    }

    Epoch         live_;
    Epoch         before_;    // the connection's before
    Epoch         from_;      // the boot the resets counted are behind of; none: the next one read
    std::uint32_t ahead_{};   // told by the flag, their boot changes not read yet
};

}   // namespace uc_log::printer::reader
