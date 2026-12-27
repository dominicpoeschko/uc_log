#pragma once

#include <string_view>

/// Where the printer finds the firmware's announced-reset block: its symbol in the map. The block, its numbers and the
/// host's pause: src/uc_log/host_rtt/AnnouncedReset.hpp (shared with the probe's firmware, which listens for a printer
/// that is away); the firmware's side: Kvasir_SDK src/kvasir/Runtime/AnnouncedReset.hpp.
namespace uc_log::printer::announced_reset {

/// The block's symbol: C linkage, so both linkers' maps carry this plain name.
inline constexpr std::string_view symbol{"kvasir_announced_reset"};

}   // namespace uc_log::printer::announced_reset
