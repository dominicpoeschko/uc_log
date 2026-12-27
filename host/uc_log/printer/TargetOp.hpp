#pragma once

// What other threads ask the printer's reader thread to do on the target (the J-Link is only ever driven from that
// thread): the control socket's read / write / halt / go / registers / write_registers, the TUI's debugger buttons
// and inspector, the loss-ledger watcher. Each op is answered with bytes: what was read, the word read back after a
// write, one byte (1 = halted) after halt / go, 19 little-endian words of registers, nothing after a register
// write, a breakpoint clear or a reset type; a wait's and a profile's answers are described at their ops.

#include "uc_log/printer/Le32.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fmt/format.h>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace uc_log::printer {

namespace target_op {
    struct Read {
        std::uint32_t address;
        std::uint32_t size;
    };

    /// Written while the core runs, then read back. DHCSR is refused: a halt written behind the J-Link DLL's back
    /// hung it for good - halt and go are ops of their own.
    struct WriteWord {
        std::uint32_t address;
        std::uint32_t value;
    };

    /// Through the probe's own calls, and only when they change something (JLINK_Go on a running core hung).
    /// `capture`: the halt is reported as if the core had stopped by itself (a `core halted:` error with its PC,
    /// the inspector's crash capture) - the TUI's Halt button; a client's halt (`capture` false) is a requested
    /// halt and captures nothing.
    struct Halt {
        bool capture{};
    };

    struct Go {};

    /// r0..r12, sp, lr, pc, xpsr, msp, psp (cortex_m::coreRegisterCount words, CortexM.hpp); only while halted.
    struct ReadRegisters {};

    /// J-Link register `index` = `value`; only while halted.
    struct WriteRegister {
        std::uint32_t index;
        std::uint32_t value;
    };

    /// Every breakpoint the probe set.
    struct ClearBreakpoints {};

    /// The J-Link reset type of the printer's ordinary resets from now on (JLINK_SetResetType; 2 = the reset
    /// line).
    struct SetResetType {
        std::uint8_t type;
    };

    /// What a Wait waits for: the value under its mask, compared without a sign.
    enum class WaitFor : std::uint8_t {
        changed,   // another value than at the first look
        equal,
        notEqual,
        below,
        above
    };

    /// Only for a transport that waits by itself (TargetPort::waitsByItself; any other refuses the op): answered
    /// when the `size` bytes at `address` - a number, low byte first - are under `mask` as `what` says, or after
    /// `most`. The reader's thread is with the transport for as long: `most` is short, and whoever waits longer asks
    /// again. The answer is a Waited's bytes (waitedBytes).
    struct Wait {
        std::uint32_t             address;
        std::uint32_t             size;   // 1 to 8
        std::uint64_t             mask;
        WaitFor                   what;
        std::uint64_t             value;   // not for `changed`
        std::chrono::milliseconds most;
    };

    struct Waited {
        bool          met{};     // false: `most` was over first
        std::uint64_t first{};   // the value at the first look, under the mask
        std::uint64_t last{};    // and at the last
        bool          operator==(Waited const&) const = default;
    };

    inline std::vector<std::byte> waitedBytes(Waited const& waited) {
        std::vector<std::byte> out;
        appendLe32(out, waited.met ? 1U : 0U);
        for(auto const value : {waited.first, waited.last}) {
            appendLe32(out, static_cast<std::uint32_t>(value));
            appendLe32(out, static_cast<std::uint32_t>(value >> 32U));
        }
        return out;
    }

    /// nullopt: `bytes` are no Waited's.
    inline std::optional<Waited> waitedOf(std::span<std::byte const> bytes) {
        if(bytes.size() != 20) { return std::nullopt; }
        auto const value = [&](std::size_t at) {
            return le32(bytes, at) | (std::uint64_t{le32(bytes, at + 4)} << 32U);
        };
        return Waited{.met = le32(bytes) != 0, .first = value(4), .last = value(12)};
    }

    /// The program counter of the cores in `cores` (bit n: the chip's core n; 0: the core the printer is attached
    /// to) is sampled from now on, for `duration`. By the probe itself where it can (a Kvasir debug probe: any of
    /// the chip's cores, between its other work), else by the reader with every ProfilePoll - then the one core the
    /// connection reaches, with no core named and told as core 0. One profile at a time. Answered with nothing.
    struct ProfileStart {
        std::uint8_t              cores;
        std::chrono::milliseconds duration;
    };

    /// How the profile stands, as a Profile's bytes (Profile.hpp: profileBytes); one that has ended is handed out
    /// whole, once.
    struct ProfilePoll {};

    /// The profile ends now: the next polls bring it.
    struct ProfileStop {};
}   // namespace target_op

using TargetOp = std::variant<target_op::Read,
                              target_op::WriteWord,
                              target_op::Halt,
                              target_op::Go,
                              target_op::ReadRegisters,
                              target_op::WriteRegister,
                              target_op::ClearBreakpoints,
                              target_op::SetResetType,
                              target_op::Wait,
                              target_op::ProfileStart,
                              target_op::ProfilePoll,
                              target_op::ProfileStop>;

/// For an error message: which op failed.
inline std::string describe(TargetOp const& op) {
    struct Describe {
        std::string operator()(target_op::Read const& r) const {
            return fmt::format("reading {} bytes at {:#010x}", r.size, r.address);
        }

        std::string operator()(target_op::WriteWord const& w) const {
            return fmt::format("writing {:#010x} at {:#010x}", w.value, w.address);
        }

        std::string operator()(target_op::Halt const&) const { return "halting the core"; }

        std::string operator()(target_op::Go) const { return "resuming the core"; }

        std::string operator()(target_op::ReadRegisters) const {
            return "reading the core registers";
        }

        std::string operator()(target_op::WriteRegister const& w) const {
            return fmt::format("writing {:#010x} into register {}", w.value, w.index);
        }

        std::string operator()(target_op::ClearBreakpoints) const {
            return "clearing the breakpoints";
        }

        std::string operator()(target_op::SetResetType const& r) const {
            return fmt::format("setting reset type {}", r.type);
        }

        std::string operator()(target_op::Wait const& w) const {
            return fmt::format("waiting for the {} bytes at {:#010x}", w.size, w.address);
        }

        std::string operator()(target_op::ProfileStart const&) const {
            return "starting a profile";
        }

        std::string operator()(target_op::ProfilePoll) const { return "reading the profile"; }

        std::string operator()(target_op::ProfileStop) const { return "stopping the profile"; }
    };

    return std::visit(Describe{}, op);
}

}   // namespace uc_log::printer
