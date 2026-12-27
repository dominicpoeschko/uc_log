#pragma once
// A probe protocol's frames over a byte stream that arrives whole and in order: the body's length as 32 bits, low byte
// first, then the body as aglio writes the message. Strict: a frame is taken at the very front of the bytes or not at
// all - nothing is searched or skipped, and what is no frame (a body longer than BodyMost, a body that is not the
// message expected, bytes left over in it) is not this protocol, which ends a reliable stream.
//
// No I/O, no heap of its own, constexpr: the probe's firmware and its clients use the same functions.

#include <aglio/inbox.hpp>
#include <aglio/packager.hpp>
#include <aglio/serializer.hpp>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <span>

namespace uc_log::probe {

template<std::uint32_t BodyMost>
struct Framing {
    using Size = std::uint32_t;

    static_assert(BodyMost <= std::numeric_limits<Size>::max() - sizeof(Size),
                  "a frame's length is 32 bits: the body and its header have to fit them");

private:
    // the length as 32 bits, no start marker, no CRC: the stream below carries every byte unchanged
    struct Config {
        using Size_t = Size;
        static constexpr Size_t maxSize{BodyMost + sizeof(Size)};
    };

public:
    using Packager = aglio::Packager<Config>;

    /// The longest body.
    static constexpr std::uint32_t bodyMost{BodyMost};
    /// The bytes in front of a body: its length.
    static constexpr std::size_t headerSize{Packager::frameHeaderSize};
    /// The longest frame: header and body.
    static constexpr std::size_t frameMost{Packager::maxFrameSize};

    static_assert(headerSize == sizeof(Size) && frameMost == std::size_t{BodyMost} + sizeof(Size));

    /// `message` appended to `out` as one frame. False: it did not fit `out` or frameMost; `out` as before.
    template<typename T,
             typename Buffer>
    static constexpr bool append(Buffer&  out,
                                 T const& message) {
        return Packager::pack(out, message);
    }

    /// The frame at the front of `in` into `message`: the bytes it took. Consumes nothing - the caller drops them.
    /// needMore carries the bytes the frame needs in all as far as known (wanted()); tooLong once the header is in.
    template<typename T>
    static constexpr std::expected<std::size_t,
                                   aglio::TakeError>
    take(std::span<std::byte const> in,
         T&                         message) {
        return Packager::take(in, message);
    }

    /// The bytes the frame at the front of `in` needs in all: headerSize until the header is there, then the whole
    /// frame (headerSize again for a header take() refuses).
    static constexpr std::size_t wanted(std::span<std::byte const> in) {
        return Packager::wanted(in);
    }

    /// The frame append() writes for `message`.
    template<typename T>
    static constexpr std::size_t packedSize(T const& message) {
        return Packager::packedSize(message);
    }

    /// The longest frame append() writes for any T (a T of static containers).
    template<typename T>
        requires aglio::HasMaxSerializedSize<T, Size>
    static constexpr std::size_t maxPackedSize = Packager::template maxPackedSize<T>;

    /// Whether every T fits a frame; false for a T without a worst case.
    template<typename T>
    static constexpr bool alwaysFits = Packager::template alwaysFits<T>;

    /// The receive side over the caller's Storage (aglio/inbox.hpp): bytes in at the back, frames out at the front.
    template<typename Storage>
    using Inbox = aglio::Inbox<Packager, Storage>;
};

}   // namespace uc_log::probe
