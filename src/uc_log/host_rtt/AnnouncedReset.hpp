#pragma once
// The host's side of an announced reset, for whoever listens for it - the printer (printer/reader/AnnouncedResets.hpp)
// or a debug probe that reads the rings on its own wires: Kvasir_SDK src/kvasir/Runtime/AnnouncedReset.hpp has the
// firmware's side and the why. The firmware bumps `request` in a 16-byte block right before it resets itself, the
// host writes `ack` and keeps off the chip until the reset is over. An RP2040 touched by a J-Link while it resets is
// "recovered" by SEGGER's DLL through the Rescue DP, which parks the core in the boot ROM. No allocation, no exception:
// a probe's firmware uses it.

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>

namespace uc_log::host_rtt::announced_reset {

/// Kvasir::AnnouncedReset::Magic / hostArmed - the same numbers.
inline constexpr std::uint32_t magicValue = 0x5253'5441U;
inline constexpr std::uint32_t hostArmed  = 0x4D52'4148U;

/// Word offsets in the block: magic, armed, request, ack.
inline constexpr std::uint32_t armedOffset = 4;
inline constexpr std::uint32_t ackOffset   = 12;
inline constexpr std::uint32_t blockSize   = 16;

/// How long the host stays off the chip after the ack (the RP2040's reboot into its boot ROM or the next image takes a
/// few ms; the firmware's grace after the ack is ~0.1 s), and the longest stay-away a firmware's request is granted
/// (its field holds up to 6553.5 s).
inline constexpr std::chrono::milliseconds printerPause{1500};
inline constexpr std::chrono::milliseconds printerPauseMax{600'000};   // 10 min

struct Block {
    std::uint32_t magic{};
    std::uint32_t armed{};
    std::uint32_t request{};
    std::uint32_t ack{};

    [[nodiscard]] constexpr bool valid() const { return magic == magicValue; }

    /// The firmware waits for an ack: a request the host has not answered.
    [[nodiscard]] constexpr bool pending() const {
        return valid() && request != 0 && request != ack;
    }

    /// How long the firmware asks the host to stay off the chip: `request` bits 31:16 in 100 ms units, 0 = the
    /// default (Kvasir::AnnouncedReset::nextRequest). A watchdog left to run out resets later than the default pause.
    [[nodiscard]] constexpr std::chrono::milliseconds stayAway() const {
        return std::chrono::milliseconds{(request >> 16U) * 100U};
    }

    /// The pause the host keeps for this request: the default, longer where the firmware asks for it, bounded.
    [[nodiscard]] constexpr std::chrono::milliseconds pause() const {
        return std::clamp(stayAway(), printerPause, printerPauseMax);
    }
};

/// The block from its 16 bytes as the target holds them (a Cortex-M: little-endian words).
constexpr Block decode(std::span<std::byte const,
                                 blockSize> raw) {
    auto const word = [&](std::size_t at) {
        return std::to_integer<std::uint32_t>(raw[at])
             | (std::to_integer<std::uint32_t>(raw[at + 1]) << 8U)
             | (std::to_integer<std::uint32_t>(raw[at + 2]) << 16U)
             | (std::to_integer<std::uint32_t>(raw[at + 3]) << 24U);
    };
    return Block{.magic = word(0), .armed = word(4), .request = word(8), .ack = word(12)};
}

}   // namespace uc_log::host_rtt::announced_reset
