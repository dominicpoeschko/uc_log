// uc_log/probe/Update.hpp: the update protocol's bytes, each message framed and taken back, its CRC, and what is not a
// message of it. The bytes are spelled out here by hand from the header's description - a 32-bit length, then aglio's
// encoding: numbers low byte first, a bool a byte, a variant's index a byte, a count 32 bits - and not computed by the
// code under test: a change of the header or of aglio's encoding that changes a byte fails this test.
#include "support/Check.hpp"
#include "uc_log/probe/Update.hpp"
#include "uc_log/probe/Wire.hpp"

#include <aglio/packager.hpp>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using namespace uc_log::probe::update;

std::vector<std::byte> bytes(std::initializer_list<unsigned> values) {
    std::vector<std::byte> out;
    for(auto const v : values) { out.push_back(static_cast<std::byte>(v)); }
    return out;
}

template<typename... Parts>
std::vector<std::byte> join(Parts const&... parts) {
    std::vector<std::byte> out;
    (out.insert(out.end(), std::ranges::begin(parts), std::ranges::end(parts)), ...);
    return out;
}

std::vector<std::byte> text(std::string_view s) {
    std::vector<std::byte> out;
    for(char const c : s) { out.push_back(static_cast<std::byte>(c)); }
    return out;
}

// the four bytes of a 32-bit number, low byte first
std::vector<std::byte> u32(std::uint32_t v) {
    return bytes({v & 0xFFU, (v >> 8U) & 0xFFU, (v >> 16U) & 0xFFU, v >> 24U});
}

template<typename T>
std::vector<std::byte> framed(T const& message) {
    std::vector<std::byte> out;
    CHECK(Frame::append(out, message), "the message fits its frame");
    return out;
}

// std::as_bytes is no constant expression: the bytes of a text as an array
template<std::size_t N>
constexpr std::array<std::byte,
                     N - 1>
constBytes(char const (&s)[N]) {
    std::string_view const       text{s, N - 1};
    std::array<std::byte, N - 1> out{};
    std::ranges::transform(text, out.begin(), [](char c) { return static_cast<std::byte>(c); });
    return out;
}

// the catalogue's check value of CRC-32/ISO-HDLC, and the same over pieces
static_assert(Crc32::of(constBytes("123456789")) == 0xCBF4'3926U);
static_assert(Crc32::of({}) == 0U);
static_assert([] {
    Crc32 crc{};
    crc.add(constBytes("1234"));
    crc.add(constBytes("56789"));
    return crc.value();
}() == 0xCBF4'3926U);

// the sizes, counted by hand: a Data's body is its index, offset, CRC, count and chunkMost bytes; a Hello's the
// status, the flag, the slot, the capacity, the stamp's count and its 128 bytes
static_assert(bodyMost == 1 + 4 + 4 + 4 + chunkMost);
static_assert(Frame::headerSize == 4 && Frame::frameMost == 4 + 4109);
static_assert(Frame::maxPackedSize<Message> == 4113 && Frame::maxPackedSize<Hello> == 4 + 139
              && Frame::maxPackedSize<Reply> == 4 + 5);

// the Opening is not the Preamble's magic, and both are 8 bytes: what a probe reads first tells the two apart
static_assert(Opening::size == 8 && uc_log::probe::Preamble::size == 16);
static_assert(Opening::matchesPrefix(uc_log::probe::Preamble::bytes(0)) == false);
static_assert(uc_log::probe::Preamble::mayBe(Opening::bytes) == false);

void theOpening() {
    auto const out = join(Opening::bytes);
    CHECK(out == text("KvUpdate"), "the opening: KvUpdate");
    CHECK(Opening::matchesPrefix(out) == true, "read back");
    CHECK(Opening::matchesPrefix(std::span{out}.first(5)) == std::nullopt,
          "five of its bytes: not yet");
    CHECK(Opening::matchesPrefix({}) == std::nullopt, "none: not yet");
    auto const preamble = uc_log::probe::Preamble::bytes(0x1234);
    CHECK(Opening::matchesPrefix(preamble) == false, "a Preamble is not the opening");
    CHECK(Opening::matchesPrefix(std::span{preamble}.first(3)) == false,
          "and says so at its third byte: Kv, then P");
}

void hello() {
    Hello const h{.status   = Status::ok,
                  .onTrial  = true,
                  .slot     = 1,
                  .capacity = 0x0020'1000,
                  .build    = uc_log::probe::Text<buildBytes>::of("b 1.2")};
    auto const  out = framed(h);
    CHECK(
      out
        == join(u32(16), bytes({0, 1, 1}), bytes({0x00, 0x10, 0x20, 0x00}), u32(5), text("b 1.2")),
      "Hello: its length, status, on trial, slot, capacity low byte first, the stamp's count and "
      "text");
    Hello      back{};
    auto const taken = Frame::take(out, back);
    CHECK(taken == out.size() && back == h, "taken back whole");
    CHECK(back.onTrial && back.build.view() == "b 1.2", "on trial, its stamp as text");
    CHECK(Frame::take(std::span{out}.first(out.size() - 1), back).error().kind
            == aglio::TakeErrorKind::needMore,
          "a byte short: not yet");

    Hello full{.status = Status::busy, .onTrial = false, .slot = 0, .capacity = 0, .build = {}};
    full.build           = uc_log::probe::Text<buildBytes>::of(std::string(buildBytes + 3, 'x'));
    auto const fullFrame = framed(full);
    Hello      fullBack{};
    CHECK(fullFrame.size() == Frame::maxPackedSize<Hello> && Frame::take(fullFrame, fullBack)
            && fullBack.build.view().size() == buildBytes && !fullBack.onTrial
            && fullBack.status == Status::busy,
          "a stamp of all 128 bytes (a longer one cut), not on trial, busy: the longest Hello");
}

void clientMessages() {
    auto out = framed(Message{Begin{.size = 0x0004'2311}});
    CHECK(out == join(u32(5), bytes({0, 0x11, 0x23, 0x04, 0x00})), "Begin: index 0 and the size");
    Message    back{};
    auto const begin = Frame::take(out, back);
    CHECK(begin == out.size() && std::holds_alternative<Begin>(back)
            && std::get<Begin>(back).size == 0x0004'2311,
          "taken back");

    auto const data = text("abc");
    auto const crc  = Crc32::of(data);
    CHECK(crc == 0x3524'41C2U, "CRC-32 of \"abc\" (zlib's crc32)");
    out = framed(Message{Data::of(0x0102'0304, data)});
    CHECK(out == join(u32(16), bytes({1, 0x04, 0x03, 0x02, 0x01}), u32(crc), u32(3), data),
          "Data: index 1, offset, the data's CRC, its count, the data");
    auto const        chunk = Frame::take(out, back);
    auto const* const d     = chunk ? std::get_if<Data>(&back) : nullptr;
    CHECK(d != nullptr && *chunk == out.size() && d->offset == 0x0102'0304 && d->crc == crc
            && std::ranges::equal(d->bytes.bytes, data)
            && d->bytes.bytes.data() == std::span{out}.subspan(out.size() - 3).data(),
          "taken back: the data where it stands in the input");

    out = framed(Message{Commit{.crc = 0xCBF4'3926U}});
    CHECK(out == join(u32(5), bytes({2, 0x26, 0x39, 0xF4, 0xCB})),
          "Commit: index 2 and the image's CRC");
    auto const commit = Frame::take(out, back);
    CHECK(commit == out.size() && std::get_if<Commit>(&back) != nullptr
            && std::get<Commit>(back).crc == 0xCBF4'3926U,
          "taken back");

    // a whole sector, the most a Data carries
    std::vector<std::byte> const sector(chunkMost, std::byte{0x5A});
    out = framed(Message{Data::of(0, sector)});
    CHECK(out.size() == Frame::maxPackedSize<Message> && Frame::take(out, back) == out.size(),
          "a Data of chunkMost bytes: the longest frame, taken");
}

void replies() {
    auto const out = framed(Reply{.status = Status::outOfOrder, .value = 4096});
    CHECK(out == join(u32(5), bytes({4, 0x00, 0x10, 0, 0})),
          "Reply: the status, then where the next Data begins");
    Reply back{};
    CHECK(Frame::take(out, back) == out.size()
            && (back == Reply{.status = Status::outOfOrder, .value = 4096}),
          "taken back");
    CHECK(Frame::take(std::span{out}.first(8), back).error().kind == aglio::TakeErrorKind::needMore,
          "eight bytes: not yet");
    // the codes, as the header numbers them
    CHECK(static_cast<unsigned>(Status::ok) == 0 && static_cast<unsigned>(Status::busy) == 1
            && static_cast<unsigned>(Status::unsupported) == 2
            && static_cast<unsigned>(Status::tooLarge) == 3
            && static_cast<unsigned>(Status::outOfOrder) == 4
            && static_cast<unsigned>(Status::badChunk) == 5
            && static_cast<unsigned>(Status::badImage) == 6
            && static_cast<unsigned>(Status::notForThisProbe) == 7
            && static_cast<unsigned>(Status::storeFailed) == 8
            && static_cast<unsigned>(Status::protocol) == 9,
          "every status its number");
    // an unknown status as the wire brings it: aglio reads an enum's number as it is
    Reply      unknown{};
    auto const taken = Frame::take(join(u32(5), bytes({200, 0, 0, 0, 0})), unknown);
    CHECK(describe(Status::badImage).contains("check value") && taken
            && describe(unknown.status) == "an unknown status",
          "each says what it means; an unknown one says so");
}

void pieces() {
    // every frame cut anywhere is "not yet" and wants what it lacks, and three in a row come out one at a time
    std::vector<std::byte> chunk(chunkMost, std::byte{0x5A});
    auto const             stream = join(framed(Message{Begin{.size = 10}}),
                                         framed(Message{Data::of(0, chunk)}),
                                         framed(Message{Commit{.crc = 7}}));
    std::size_t            at{};
    unsigned               messages{};
    bool                   allNeedMore{true};
    while(at != stream.size()) {
        auto const rest = std::span<std::byte const>{stream}.subspan(at);
        Message    m{};
        auto const taken = Frame::take(rest, m);
        CHECK(taken.has_value(), "a whole message");
        if(!taken) { break; }
        for(std::size_t n = 0; n != *taken; ++n) {
            Message    part{};
            auto const r = Frame::take(rest.first(n), part);
            allNeedMore  = allNeedMore && !r && r.error().kind == aglio::TakeErrorKind::needMore
                        && r.error().wanted == (n < Frame::headerSize ? Frame::headerSize : *taken);
        }
        at += *taken;
        ++messages;
    }
    CHECK(messages == 3 && allNeedMore, "three messages, each cut short anywhere not yet whole");
}

void notMessages() {
    Message m{};
    CHECK(Frame::take(join(u32(5), bytes({3, 0, 0, 0, 0})), m).error().kind
            == aglio::TakeErrorKind::malformed,
          "an index no message has");
    CHECK(Frame::take(join(u32(6), bytes({0, 0, 0, 0, 0, 0})), m).error().kind
            == aglio::TakeErrorKind::malformed,
          "a byte left over behind a Begin");
    // a Data of no bytes is a frame: whether it is a message to take is the probe's (it answers protocol)
    CHECK(Frame::take(join(u32(13), bytes({1}), u32(0), u32(0), u32(0)), m) == 4U + 13U
            && std::get_if<Data>(&m) != nullptr && std::get<Data>(m).bytes.bytes.empty(),
          "a Data of no bytes: taken, empty");
    // one byte more than a chunk: its body is longer than any message - refused by the length alone
    CHECK(Frame::take(u32(bodyMost + 1), m).error().kind == aglio::TakeErrorKind::tooLong,
          "a body one byte longer than the longest Data: too long");
    CHECK(Frame::take(u32(bodyMost), m).error()
            == (aglio::TakeError{.kind = aglio::TakeErrorKind::needMore, .wanted = 4 + bodyMost}),
          "one of the longest Data's length: wait for it");
    // a count over chunkMost in a frame that would hold it
    auto over = join(u32(bodyMost), bytes({1}), u32(0), u32(0), u32(chunkMost + 1));
    over.resize(4 + bodyMost, std::byte{0});
    CHECK(Frame::take(over, m).error().kind == aglio::TakeErrorKind::malformed,
          "a Data counting chunkMost + 1 bytes: malformed");
}

}   // namespace

int main(int    argc,
         char** argv) {
    return uc_log::test::run(argc,
                             argv,
                             {
                               {      "magic",     theOpening},
                               {      "hello",          hello},
                               {   "messages", clientMessages},
                               {    "replies",        replies},
                               {     "pieces",         pieces},
                               {"notMessages",    notMessages},
    });
}
