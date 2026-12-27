#pragma once
// What the decoder of one up ring holds between two sessions, or two printers: the bytes of a record that is not whole
// yet, and whether bytes in front of them are lost.
//
// Both go on together. The bytes alone say nothing of a hole in front of them: a decoder that begins with them, or with
// the ring's next bytes, takes the rest of the record the hole cut for damage of the stream.
#include <cstddef>
#include <optional>
#include <vector>

namespace uc_log { namespace printer {

    struct Unfinished {
        std::vector<std::byte> bytes{};
        /// Bytes in front of `bytes` are lost and no whole record was found behind them yet: how many bytes of the
        /// records the hole cut were dropped until now, for the message that says it.
        std::optional<std::size_t> behindHole{};

        /// Whether the next decoder needs none of it.
        [[nodiscard]] bool nothing() const { return bytes.empty() && !behindHole; }

        bool operator==(Unfinished const&) const = default;
    };

}}   // namespace uc_log::printer
