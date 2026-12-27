#pragma once

// What the printer's main asks of its reader beyond the target's door (TargetPort.hpp), whatever transport the reader
// reads through: the waits of a flash and a reset, and two facts for the status. The reader (RttReader.hpp)
// implements it; main holds one through this interface and never sees the transport.

#include "uc_log/printer/TargetPort.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <string>

namespace uc_log::printer {

class ReaderPort : public TargetPort {
public:
    /// Flashes the image and returns once the log runs again. From any thread but the reader's. `cancelled`: the
    /// caller gives up early (printer stopping, client gone).
    virtual std::expected<void,
                          std::string>
    flashAndWait(std::chrono::milliseconds    timeout,
                 std::function<bool()> const& cancelled) = 0;

    /// The same for a reset; `line`: through the target's reset line.
    virtual std::expected<void,
                          std::string>
    resetAndWait(std::chrono::milliseconds    timeout,
                 std::function<bool()> const& cancelled,
                 bool                         line) = 0;

    [[nodiscard]] virtual bool isRamImage() const = 0;

    /// bytes of log read from the target's rings since the printer started
    [[nodiscard]] virtual std::uint64_t rttBytes() const = 0;
};

}   // namespace uc_log::printer
