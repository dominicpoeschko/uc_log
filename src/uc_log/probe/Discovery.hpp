#pragma once
// Finding Kvasir debug probes on a network. A client sends a question as one UDP datagram - to the group below, which
// every probe on the link has joined, or to an address it knows - and every probe that receives it answers the
// sender's address and port with what a list of probes shows and a connection needs: its name, serial number, build
// stamp, its control and stream ports, and the schema hash of its Wire.hpp, so that a list says "another protocol"
// before anyone connects. The probe's address is where the answer came from.
//
// The messages are aglio structs written whole into the datagram - the datagram's end is the message's end, no frame
// around it -, with a count of one byte (SizeT): every number little endian, a text a length byte and that many
// bytes. They are no part of the schema hash: a probe and a client built from different texts of Wire.hpp still find
// each other here - that is what the hash in the answer is for. One header for both ends, the standard library and
// aglio alone (no mp-units), every function constexpr.
//
// Not slook's protocol, though its pattern - a question to a site-local group, answered to the asker - and its group:
// a slook answer is a service's name, addresses and one port, and a list of probes needs more before it connects -
// the serial number that --probe names, the build, both ports, and the schema hash that marks a probe of another
// protocol.

#include "uc_log/probe/Text.hpp"

#include <aglio/codec.hpp>
#include <aglio/serialization_buffers.hpp>
#include <aglio/serializer.hpp>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace uc_log::probe::discovery {

/// The UDP port a probe answers on: next to its control and stream ports (15373, 15374).
inline constexpr std::uint16_t port{15375};

/// The IPv4 group a probe joins: one of the IPv4 Local Scope, 239.255.0.0/16 (RFC 2365 6.1), which does not leave the
/// site. The group slook's service discovery uses too; on this port no slook peer hears a probe's datagrams.
inline constexpr std::string_view group{"239.255.13.37"};

/// The longest name and the longest build stamp an answer carries (Wire.hpp's Limit::name and Limit::build).
inline constexpr std::size_t nameBytes{32};
inline constexpr std::size_t buildBytes{128};

/// What a count is on the wire: a byte (the longest text is the build stamp's 128).
using SizeT = std::uint8_t;

using Name  = Text<nameBytes>;
using Build = Text<buildBytes>;

/// A client's question: a number it chose, which every answer to it carries back.
struct Question {
    aglio::Constant<"KvProbe?"> magic{};
    std::uint32_t               nonce{};
    constexpr bool              operator==(Question const&) const = default;
};

/// What a probe says of itself.
struct Answer {
    aglio::Constant<"KvProbe!"> magic{};
    std::uint32_t  nonce{};   // the question's: an answer to another question is not this search's
    std::uint64_t  schemaHash{};
    std::uint32_t  serial{};
    std::uint16_t  controlPort{};
    std::uint16_t  streamPort{};
    std::uint8_t   sessions{};   // clients connected when it answered
    Name           name{};       // the probe's host name (its mDNS name without ".local")
    Build          build{};      // its firmware's build stamp
    constexpr bool operator==(Answer const&) const = default;
};

/// A question's bytes, and the most an answer has (both texts at their longest).
inline constexpr std::size_t questionBytes{aglio::serializedSizeV<Question, SizeT>};
inline constexpr std::size_t answerMostBytes{aglio::maxSerializedSizeV<Answer, SizeT>};

constexpr std::array<std::byte,
                     questionBytes>
question(std::uint32_t nonce) {
    return aglio::bytesOf<SizeT>(Question{.magic = {}, .nonce = nonce});
}

/// The nonce of a question; nullopt: these bytes are none (another length, another magic).
constexpr std::optional<std::uint32_t> parseQuestion(std::span<std::byte const> in) {
    Question read{};
    if(!aglio::decode<SizeT>(in, read)) { return std::nullopt; }
    return read.nonce;
}

/// `answer` into `out`: the bytes it took.
constexpr std::size_t write(Answer const&              answer,
                            std::span<std::byte,
                                      answerMostBytes> out) {
    aglio::SpanBuffer buffer{out};
    // a Text holds no more than its most, which a count of a byte holds: every answer fits answerMostBytes
    if(!aglio::encode<SizeT>(buffer, answer)) { return 0; }
    return buffer.size();
}

/// An answer; nullopt: these bytes are none - another magic, a text longer than its most, bytes missing or left over.
constexpr std::optional<Answer> parseAnswer(std::span<std::byte const> in) {
    Answer read{};
    if(!aglio::decode<SizeT>(in, read)) { return std::nullopt; }
    return read;
}

}   // namespace uc_log::probe::discovery
