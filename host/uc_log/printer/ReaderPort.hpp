#pragma once

// What the printer's main asks of its reader beyond the target's door (TargetPort.hpp), whatever transport the reader
// reads through: the waits of a flash and a reset, and two facts for the status. The reader of a backend
// (RttReader.hpp) implements it, and the one in front of them that changes from one backend to the other
// (SwitchingReader.hpp), which main holds; neither sees the transport.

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

/// The reader of one backend.
class BackendReader : public ReaderPort {
public:
    /// Ends the session for good while the printer goes on through another backend: its thread is joined when this
    /// returns, every line it read is in the log, and a place a probe kept for it is closed (the probe would read the
    /// rings on for it, beside the reader that follows). Not at the printer's end: the destructor alone leaves the
    /// place to the next printer. Nobody waits in the reader by then.
    virtual void leave() = 0;
};

}   // namespace uc_log::printer
