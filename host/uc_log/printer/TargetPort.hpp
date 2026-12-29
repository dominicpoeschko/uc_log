#pragma once

// The printer's one door to the target, as the window, the control socket and the inspector see it. The reader
// (BasicRttReader) implements it; every request that touches the core or memory goes through `accessTarget`,
// the reader thread's TargetOp queue (printer/TargetOp.hpp: queued -> taken | abandoned). The phase-level requests
// (flash, reset, J-Link reset, probe list) are flags the reader serves outside its sessions: a flash with no
// session running must work, and nobody waits for them here.

#include "uc_log/printer/ProbeInUse.hpp"
#include "uc_log/printer/TargetOp.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace uc_log::printer {

class TargetPort {
public:
    /// Bytes per op, or why not.
    using Result = std::expected<std::vector<std::vector<std::byte>>, std::string>;

    /// Long enough for a busy probe: on an RP2040 at 2 MHz SWD under a log flood one pass of the reader took over
    /// 250 ms (the DLL's own RTT polling holds the probe), and pokes failed.
    static constexpr std::chrono::milliseconds defaultTimeout{2000};

    /// The RTT link as the probe reports it (JLINK_RTTERMINAL_Control's status).
    struct LinkStatus {
        std::uint32_t numBytesTransferred{};
        std::uint32_t numBytesRead{};
        int           hostOverflowCount{};
        int           isRunning{};
        int           numUpBuffers{};
        int           numDownBuffers{};
    };

    struct Probe {
        std::uint32_t serialNumber{};
        std::string   product{};
        std::string   nickName{};
        bool          onUsb{};
        bool          kvasir{};   // a Kvasir debug probe; else a J-Link
    };

    /// The probes found - J-Links and Kvasir probes alike, whichever kind the printer uses now - and why one of the
    /// kinds, or some of it, could not be looked for.
    struct ProbeList {
        std::vector<Probe>       probes{};
        std::vector<std::string> notes{};
    };

    /// What refreshProbes looks for. A search for J-Links holds the log up where a J-Link is in use (its DLL answers
    /// one thread), one for Kvasir probes never does.
    enum class ProbeKinds : std::uint8_t { all, kvasir };

    /// What the printer is told to connect to: a probe of either kind (`backend`). By address: the probe at `host`. On
    /// USB: the J-Link `probe` names by its serial number or nickname, the Kvasir probe it names by its serial number
    /// in 8 hexadecimal digits - empty: the only one there. By a search: the Kvasir probe `probe` names (its name or
    /// serial number; empty: the only one that answers).
    struct ConnectionSettings {
        Backend     backend{Backend::jlink};
        ConnectBy   by{ConnectBy::usb};
        std::string host{};
        std::string probe{};

        bool operator==(ConnectionSettings const&) const = default;
    };

    TargetPort()                             = default;
    TargetPort(TargetPort const&)            = delete;
    TargetPort& operator=(TargetPort const&) = delete;
    virtual ~TargetPort()                    = default;

    /// Runs `ops` on the reader thread, in order, the core running unless an op halts it. From any thread; blocks
    /// until done or `timeout` (then the ops are withdrawn, never half run).
    virtual Result accessTarget(std::span<printer::TargetOp const> ops,
                                std::chrono::milliseconds          timeout) = 0;

    /// The transport waits for a value in the target by itself (target_op::Wait); false: a wait is the caller's
    /// reads.
    [[nodiscard]] virtual bool waitsByItself() const { return false; }

    /// How the window and the messages name what the printer is connected through (the transport's own name:
    /// "J-Link", "Kvasir probe").
    [[nodiscard]] virtual std::string_view toolName() const = 0;

    /// The probe of the last connection; nullopt before the first.
    [[nodiscard]] virtual std::optional<ProbeInUse> probeInUse() const = 0;

    [[nodiscard]] virtual LinkStatus    linkStatus() const = 0;
    [[nodiscard]] virtual bool          isHalted() const   = 0;
    [[nodiscard]] virtual bool          isFlashing() const = 0;
    [[nodiscard]] virtual std::uint64_t sessionCount() const
      = 0;   // a new session: records and map again

    virtual void flash()       = 0;
    virtual void resetTarget() = 0;
    virtual void resetJLink()  = 0;

    /// Asks for the probes to be listed; getProbes() has the result once getProbesVersion() moved.
    virtual void                        refreshProbes(ProbeKinds kinds) = 0;
    [[nodiscard]] virtual ProbeList     getProbes() const               = 0;
    [[nodiscard]] virtual std::uint64_t getProbesVersion() const        = 0;

    /// Why the printer cannot use a probe of that kind; empty: it can.
    [[nodiscard]] virtual std::string backendRefused(Backend /*backend*/) const { return {}; }

    virtual void setConnection(ConnectionSettings settings) = 0;
    virtual void setNoLogTimeout(std::uint32_t seconds)     = 0;
};

}   // namespace uc_log::printer
