#pragma once
// A probe's own firmware written over its control port: a protocol of its own beside the Preamble (Wire.hpp), outside
// the schema hash like the Preamble. It is what makes a probe of another schema reachable - when the two hashes differ
// no message of Wire.hpp can be exchanged, and that is when a probe needs a new firmware. So nothing here changes with
// Wire.hpp: the messages are aglio structs of their own, framed as Wire.hpp's are (Framing.hpp: the body's length as
// 32 bits, then the body), and there is no version. What does change them is aglio's encoding: the golden bytes in
// uc_log's tests pin what this protocol relies on (numbers little endian, a bool a byte, a variant's index a byte, a
// range's count 32 bits). A change of these messages or of that encoding is a new update protocol: a probe running the
// old one cannot be updated by the new tool (it hears the Opening but its Hello is no frame of this one), only
// through its own debug port or by the tool built with its firmware.
//
// On a control connection:
//
//   probe -> client  its Preamble, 16 bytes, as on every control connection
//   client -> probe  Opening, the 8 bytes "KvUpdate", where a client's own Preamble would be
//   probe -> client  a Hello frame: whether an update can be taken now (Status; the probe closes behind any other),
//                    whether the running image is on trial, the slot it came from, the longest image (capacity) and
//                    its build stamp
//   client -> probe  Message frames: Begin (the image's size, 1 to capacity), Data (an offset, the CRC-32 of its bytes,
//                    1 to chunkMost bytes), Commit (the CRC-32 of the whole image, offset 0 to size)
//   probe -> client  a Reply frame for each Begin, Data and Commit, in order: Status, and the bytes of the image taken
//                    so far - where the next Data begins
//
// A Data begins where the one before it ended; the image is the Data from 0 to the Begin's size. A Commit's Reply
// `ok` says the image was read back whole and is one for this probe: the probe then starts it, on trial, and keeps
// it only once a client has reached it (any Preamble or Opening on a channel of the new image) - else the next start
// is the image before it again. Every other status ends the update and the connection, behind the Reply; so does a
// connection that ends before the Commit, and a frame that is no Message. Neither changes the image that runs, and
// the next update begins at 0.
//
// CRC-32: CRC-32/ISO-HDLC (zlib, Ethernet) - the reflected polynomial 0xEDB88320 (SAM D21 datasheet, DSU CRC32: "the
// industry standard CRC32 algorithm using the generator polynomial 0xEDB88320 (reversed representation)", md l.3242),
// initial value and final XOR 0xFFFFFFFF; check value 0xCBF43926 for "123456789" (Kvasir_SDK Util/Crc.hpp,
// Presets::crc32IsoHdlc). std and aglio only (no mp-units): the probe's firmware and the host both compile it.

#include "uc_log/probe/Framing.hpp"
#include "uc_log/probe/Text.hpp"

#include <aglio/serializer.hpp>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <variant>

namespace uc_log::probe::update {

/// What a client sends where its Preamble would be.
using Opening = aglio::Constant<"KvUpdate">;

/// Bytes of one Data at most: a sector of the flash of every chip a probe runs on.
inline constexpr std::size_t chunkMost{4096};
/// Bytes of the build stamp in a Hello: the whole of one (Wire.hpp's Limit::build).
inline constexpr std::size_t buildBytes{128};

enum class Status : std::uint8_t {
    ok   = 0,
    busy = 1,          // another update runs, or the image that runs is on trial and not kept yet
    unsupported = 2,   // this probe cannot take an image now (on a board: no place for a second image)
    tooLarge        = 3,   // the Begin's size is 0 or more than the capacity
    outOfOrder      = 4,   // a Data that does not begin where the one before ended
    badChunk        = 5,   // a Data whose CRC does not hold, or that reaches past the Begin's size
    badImage        = 6,   // the Commit's CRC is not the one of the image the Data made
    notForThisProbe = 7,   // a whole image, but not one of this probe's firmware for its chip
    storeFailed     = 8,   // the probe could not write it, or read back what it did not write
    protocol = 9   // a message in the wrong place (a Data before a Begin, a Commit before the last Data),
                   // or one that is no message of this protocol
};

[[nodiscard]] constexpr std::string_view describe(Status status) {
    switch(status) {
    case Status::ok:          return "ok";
    case Status::busy:        return "another update runs, or the image that runs is not kept yet";
    case Status::unsupported: return "this probe cannot take a new firmware now";
    case Status::tooLarge:    return "the image is empty or too large for the probe";
    case Status::outOfOrder:  return "a piece of the image came out of order";
    case Status::badChunk:    return "a piece of the image was damaged on its way";
    case Status::badImage:    return "the image's check value does not hold";
    case Status::notForThisProbe: return "the image is not a firmware of this probe for its chip";
    case Status::storeFailed:     return "the probe could not store the image";
    case Status::protocol:        return "the update protocol was broken";
    }
    return "an unknown status";
}

// ---- CRC-32 ---------------------------------------------------------------------------------------------------------
/// CRC-32/ISO-HDLC over bytes given in as many pieces as they come.
class Crc32 {
public:
    constexpr void add(std::span<std::byte const> bytes) {
        for(auto const b : bytes) {
            state_ ^= std::to_integer<std::uint32_t>(b);
            for(int bit = 0; bit != 8; ++bit) {
                state_ = (state_ >> 1U) ^ ((state_ & 1U) != 0 ? polynomial : 0U);
            }
        }
    }

    [[nodiscard]] constexpr std::uint32_t value() const { return state_ ^ 0xFFFF'FFFFU; }

    [[nodiscard]] static constexpr std::uint32_t of(std::span<std::byte const> bytes) {
        Crc32 crc{};
        crc.add(bytes);
        return crc.value();
    }

private:
    static constexpr std::uint32_t polynomial{0xEDB8'8320U};
    std::uint32_t                  state_{0xFFFF'FFFFU};
};

// ---- the messages ---------------------------------------------------------------------------------------------------
/// The probe's first frame behind the Opening.
struct Hello {
    Status       status{};
    bool         onTrial{};   // the image that runs is on trial: not kept yet
    std::uint8_t slot{};   // which of the probe's two places for an image the running one came from
    std::uint32_t    capacity{};   // bytes the other place takes: the longest image
    Text<buildBytes> build{};      // the running image's build stamp
    bool             operator==(Hello const&) const = default;
};

struct Begin {
    std::uint32_t size{};
    bool          operator==(Begin const&) const = default;
};

/// A piece of the image. Read from a frame, `bytes` points into what it was taken from: valid while those bytes are.
struct Data {
    std::uint32_t               offset{};
    std::uint32_t               crc{};   // of `bytes`
    aglio::BytesView<chunkMost> bytes{};
    bool                        operator==(Data const&) const = default;

    /// The piece `bytes` at `offset`, its CRC computed here.
    static constexpr Data of(std::uint32_t              offset,
                             std::span<std::byte const> bytes) {
        return Data{.offset = offset, .crc = Crc32::of(bytes), .bytes = {.bytes = bytes}};
    }
};

struct Commit {
    std::uint32_t crc{};
    bool          operator==(Commit const&) const = default;
};

/// What a client sends behind the Opening, one frame each.
using Message = std::variant<Begin, Data, Commit>;

struct Reply {
    Status        status{};
    std::uint32_t value{};
    bool          operator==(Reply const&) const = default;
};

/// The longest body: a Data of chunkMost bytes.
inline constexpr std::uint32_t bodyMost{aglio::maxSerializedSizeV<Message, std::uint32_t>};

/// The frames both ends write and take.
using Frame = Framing<bodyMost>;

static_assert(Frame::alwaysFits<Message> && Frame::alwaysFits<Hello> && Frame::alwaysFits<Reply>,
              "every message of the update protocol fits its frame");

}   // namespace uc_log::probe::update
