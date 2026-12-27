// uc_log/probe/Framing.hpp, Rpc.hpp and the schema hash of Wire.hpp: the frames Wire's Frame (a Framing) writes and
// takes are a reference framing's - written here by hand, as the protocol describes a frame: the body's length in 32
// bits, low byte first, then the body; nothing searched, a body that is no message or has bytes left over refused -
// byte for byte and verdict for verdict at every cut; Wire's Request and Answer (Rpc's) are, on the wire and in aglio's
// shape, plain structs of a tag and the body or the result; an answer is checked tag first, then refusal, then reply;
// the schema hash is the text and the shape.
#include "support/Check.hpp"
#include "uc_log/probe/Framing.hpp"
#include "uc_log/probe/HostWire.hpp"
#include "uc_log/probe/Rpc.hpp"
#include "uc_log/probe/Session.hpp"

#include <aglio/codec.hpp>
#include <aglio/packager.hpp>
#include <aglio/serialization_buffers.hpp>
#include <aglio/shape.hpp>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <mp-units/systems/si.h>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

// toy protocols for Rpc's checks, and Wire's request and answer as plain structs: glaze reflects only structs with
// linkage, so a named namespace
namespace uc_log_test_probe_rpc {
struct PlainRequest {
    std::uint32_t                 tag{};
    uc_log::probe::HostWire::Body body{};
    bool                          operator==(PlainRequest const&) const = default;
};

struct PlainAnswer {
    std::uint32_t                                                         tag{};
    std::expected<uc_log::probe::HostWire::Reply, uc_log::probe::Refusal> result{};
    bool operator==(PlainAnswer const&) const = default;
};

struct Pong {
    std::uint8_t   n{};
    constexpr bool operator==(Pong const&) const = default;
};

struct Lost {
    constexpr bool operator==(Lost const&) const = default;
};

struct Ping {
    using Reply = Pong;
    std::uint8_t   n{};
    constexpr bool operator==(Ping const&) const = default;
};

struct Orphan {   // names a reply the protocol does not have
    using Reply                                    = Lost;
    constexpr bool operator==(Orphan const&) const = default;
};

struct Mute {   // names none
    constexpr bool operator==(Mute const&) const = default;
};

struct No {
    std::uint8_t   why{};
    constexpr bool operator==(No const&) const = default;
};

using Toy        = uc_log::probe::Rpc<std::variant<Ping>, std::variant<Pong>, No>;
using WithOrphan = uc_log::probe::Rpc<std::variant<Ping, Orphan>, std::variant<Pong>, No>;
using WithMute   = uc_log::probe::Rpc<std::variant<Ping, Mute>, std::variant<Pong>, No>;
using Twice      = uc_log::probe::Rpc<std::variant<Ping, Ping>, std::variant<Pong>, No>;
}   // namespace uc_log_test_probe_rpc

namespace {

using namespace uc_log::probe;
using W       = HostWire;
using R       = Rpc<W::Body, W::Reply, Refusal>;
namespace si  = mp_units::si;
namespace toy = uc_log_test_probe_rpc;

using Bytes = std::vector<std::byte>;

// ---- F4: the sizes, at compile time
static_assert(std::is_same_v<Frame,
                             Framing<Limit::frameBody>>);
static_assert(Frame::headerSize == 4);
static_assert(Frame::frameMost == 6148 && Frame::bodyMost == Limit::frameBody);
static_assert(Frame::maxPackedSize<W::StreamAck> == 12);
static_assert(Frame::alwaysFits<W::StreamAck> && !Frame::alwaysFits<W::Request>);
static_assert([] {
    std::array<std::byte, 12> memory{};
    aglio::SpanBuffer         out{memory};
    W::StreamAck              back{};
    return Frame::append(out, W::StreamAck{.position = 0x0102'0304'0506'0708ULL})
        && out.size() == 12 && memory[0] == std::byte{8} && memory[4] == std::byte{0x08}
        && Frame::take(out.written(), back) == std::expected<std::size_t, aglio::TakeError>{12}
        && back.position == 0x0102'0304'0506'0708ULL;
}());
// a frame one byte too long for its buffer is refused, the buffer as before
static_assert([] {
    std::array<std::byte, 11> memory{};
    aglio::SpanBuffer         out{memory};
    return !Frame::append(out, W::StreamAck{}) && out.empty();
}());

// ---- R: Wire's Request and Answer are Rpc's, in aglio's shape a plain struct of the same members (it hashes the
// members' names)
static_assert(std::is_same_v<W::Request,
                             R::Request>
              && std::is_same_v<W::Answer,
                                R::Answer>);
static_assert(aglio::shapeHashV<std::uint32_t,
                                toy::PlainRequest>
              == aglio::shapeHashV<std::uint32_t,
                                   W::Request>);
static_assert(aglio::shapeHashV<std::uint32_t,
                                toy::PlainAnswer>
              == aglio::shapeHashV<std::uint32_t,
                                   W::Answer>);
static_assert(R::answersEveryRequest);
static_assert(R::isAnswer<W::Answer> && R::isAnswer<toy::PlainAnswer> && !R::isAnswer<W::Request>);
static_assert(R::isRequest<W::Hello> && R::isRequest<W::Access> && !R::isRequest<W::Welcome>);
static_assert(toy::Toy::answersEveryRequest);
static_assert(!toy::WithOrphan::answersEveryRequest && !toy::WithOrphan::isRequest<toy::Orphan>);
static_assert(!toy::WithMute::answersEveryRequest && !toy::WithMute::isRequest<toy::Mute>);
static_assert(!toy::Twice::isRequest<toy::Ping>);

// ---- R4: all of it at compile time
static_assert([] {
    using T = toy::Toy;
    T::Answer const answer{.tag = 3, .result = std::variant<toy::Pong>{toy::Pong{.n = 9}}};
    auto const      reply = T::replyFor<toy::Ping>(answer, 3);
    auto const      other = T::check<toy::Ping>(answer, 4);
    T::Answer const no{.tag = 4, .result = std::unexpected{toy::No{.why = 2}}};
    auto const      refused = T::replyFor<toy::Ping>(no, 4);
    return reply && reply->n == 9 && !other && other.error().kind == MismatchKind::otherTag
        && other.error().answered == 3 && !refused && refused.error().kind == MismatchKind::refused
        && refused.error().refusal == toy::No{.why = 2}
        && T::request(5, toy::Ping{.n = 1}) == T::Request{.tag = 5, .body = toy::Ping{.n = 1}};
}());

// ---- H1, H2: the schema hash = the text, mixed with the shape
static_assert(W::shape == wireShape);
static_assert(schemaHash
              == Detail::mix(Detail::sourceHash(),
                             wireShape));
static_assert(schemaHash != Detail::sourceHash() && wireShape != 0);
// mix is FNV-1a 64 on from its first argument over the second's 8 bytes, low byte first (computed by hand)
static_assert(Detail::mix(0xCBF2'9CE4'8422'2325ULL,
                          0)
              == 0xA8C7'F832'281A'39C5ULL);
static_assert(Detail::mix(1,
                          0x0102'0304'0506'0708ULL)
              == 0x62DF'1517'AA90'60B1ULL);
// the shape leaves capacities out (Detail::ShapeFamily's dynamic std::span stands for every family - a std::array
// would put its count in), not the fields
static_assert(aglio::shapeHashV<std::uint32_t,
                                W::StreamAck>
              != aglio::shapeHashV<std::uint32_t,
                                   W::StreamOpen>);

template<typename Variant,
         typename F>
void forEachAlternative(F&& f) {
    [&]<std::size_t... I>(std::index_sequence<I...>) {
        (f(std::in_place_index<I>), ...);
    }(std::make_index_sequence<std::variant_size_v<Variant>>{});
}

// The reference framing: a frame as the protocol describes it, by hand over aglio's whole-buffer codec of the body.
namespace Reference {
    enum class Error : std::uint8_t { needMore, tooLong, malformed };

    template<typename T>
    bool append(Bytes&   out,
                T const& message) {
        Bytes body;
        if(!aglio::encode<std::uint32_t>(body, message) || body.size() > Limit::frameBody) {
            return false;
        }
        auto const length = static_cast<std::uint32_t>(body.size());
        for(unsigned i = 0; i != 4; ++i) {
            out.push_back(static_cast<std::byte>((length >> (8U * i)) & 0xFFU));
        }
        out.insert(out.end(), body.begin(), body.end());
        return true;
    }

    template<typename T>
    std::expected<std::size_t,
                  Error>
    take(std::span<std::byte const> in,
         T&                         message) {
        if(in.size() < 4) { return std::unexpected{Error::needMore}; }
        std::uint32_t length{};
        for(std::size_t i = 0; i != 4; ++i) {
            length |= static_cast<std::uint32_t>(std::to_integer<std::uint32_t>(in[i]) << (8U * i));
        }
        if(length > Limit::frameBody) { return std::unexpected{Error::tooLong}; }
        if(in.size() - 4 < length) { return std::unexpected{Error::needMore}; }
        if(!aglio::decode<std::uint32_t>(in.subspan(4, length), message)) {
            return std::unexpected{Error::malformed};
        }
        return 4 + std::size_t{length};
    }

    aglio::TakeErrorKind kindOf(Error error) {
        switch(error) {
        case Error::needMore:  return aglio::TakeErrorKind::needMore;
        case Error::tooLong:   return aglio::TakeErrorKind::tooLong;
        case Error::malformed: break;
        }
        return aglio::TakeErrorKind::malformed;
    }
}   // namespace Reference

// the reference and Frame on the same bytes: the same verdict and, taken, the same message; needMore wants what
// wanted() says
template<typename T>
bool sameTake(std::span<std::byte const> in) {
    T          old{};
    T          now{};
    auto const a = Reference::take(in, old);
    auto const b = Frame::take(in, now);
    if(a.has_value() != b.has_value()) { return false; }
    if(a) { return *a == *b && old == now; }
    if(Reference::kindOf(a.error()) != b.error().kind) { return false; }
    return b.error().kind != aglio::TakeErrorKind::needMore
        || b.error().wanted == Frame::wanted(in);
}

int framesCompared{};

// F1 + F2: the same frame from both, and the same verdict at every cut of it
template<typename T>
void sameFrames(T const&    message,
                char const* what) {
    Bytes old;
    Bytes now;
    CHECKF(Reference::append(old, message), "%s: the reference takes it", what);
    CHECKF(Frame::append(now, message), "%s: Frame takes it", what);
    CHECKF(old == now, "%s: the same bytes", what);
    CHECKF(Frame::packedSize(message) == now.size(), "%s: packedSize is the frame's", what);
    for(std::size_t n = 0; n <= now.size(); ++n) {
        if(!sameTake<T>(std::span<std::byte const>{now}.first(n))) {
            CHECKF(false, "%s: %zu of %zu bytes, another verdict", what, n, now.size());
            return;
        }
    }
    ++framesCompared;
}

std::vector<W::Request> requests() {
    std::vector<W::Request> all;
    std::uint32_t           tag{1};
    forEachAlternative<W::Body>(
      [&](auto index) { all.push_back(W::Request{.tag = tag++, .body = W::Body{index}}); });
    W::Access access{};
    access.ops.assign(Limit::accessOps,
                      AccessOp{.kind = AccessKind::write, .address = 0x2000'0000, .size = 128});
    access.data.assign(Limit::accessBytes, std::byte{0xA5});
    all.push_back(W::Request{.tag = 0xFFFF'FFFF, .body = access});
    all.push_back(W::Request{.tag = 7, .body = W::Hello{.client = std::string(Limit::name, 'n')}});
    all.push_back(W::Request{
      .tag  = 8,
      .body = W::Attach{.chip     = Chip::rp2350,
                        .core     = 1,
                        .speedCap = 25'000 * si::kilo<si::hertz>,
                        .debugKey = DebugKey{1, 2, 3, 4, 5, 6, 7, 8}}
    });
    all.push_back(W::Request{
      .tag  = 9,
      .body = W::Reset{.kind         = ResetKind::line,
                       .haltAtVector = true,
                       .low          = Millis{20},
                       .before       = {WriteWord{.address = 1, .value = 2}}}
    });
    return all;
}

std::vector<W::Answer> answers() {
    std::vector<W::Answer> all;
    std::uint32_t          tag{1};
    forEachAlternative<W::Reply>(
      [&](auto index) { all.push_back(W::Answer{.tag = tag++, .result = W::Reply{index}}); });
    all.push_back(
      W::Answer{.tag = 40, .result = std::unexpected{Refusal{.why = Failure::locked, .at = 3}}});
    W::Accessed accessed{};
    accessed.data.assign(Limit::accessBytes, std::byte{0x5A});
    all.push_back(W::Answer{.tag = 41, .result = W::Reply{accessed}});
    all.push_back(W::Answer{
      .tag    = 42,
      .result = W::Reply{W::Welcome{.session = 2, .serial = 3, .run = 4, .build = "a build"}}});
    return all;
}

std::vector<W::Block> blocks() {
    std::vector<W::Block> all;
    std::uint64_t         at{1};
    using BlockBody = decltype(W::Block::body);
    forEachAlternative<BlockBody>([&](auto index) {
        all.push_back(
          W::Block{.at = ProbeTime{at++}, .position = std::nullopt, .body = BlockBody{index}});
        all.push_back(W::Block{.at = ProbeTime{at++}, .position = at, .body = BlockBody{index}});
    });
    W::RttData data{.ring = 7, .epoch = 3, .offset = 0xFFFF'FFF0, .data = {}};
    data.data.assign(Limit::rttData, std::byte{0x11});
    all.push_back(W::Block{.at = ProbeTime{~std::uint64_t{}}, .position = 99, .body = data});
    return all;
}

// F1, F2: every request, answer and block, and the stream's own messages
void sameAsReference() {
    for(auto const& request : requests()) { sameFrames(request, "a request"); }
    for(auto const& answer : answers()) { sameFrames(answer, "an answer"); }
    for(auto const& block : blocks()) { sameFrames(block, "a block"); }
    sameFrames(W::StreamOpen{.session = 0xFFFF}, "StreamOpen");
    sameFrames(W::StreamAck{.position = 0x8000'0000'0000'0001ULL}, "StreamAck");
    CHECKF(framesCompared == 31 + 4 + 23 + 3 + 24 + 1 + 2,
           "every message compared (%d)",
           framesCompared);
}

Bytes header(std::uint32_t length) {
    return {static_cast<std::byte>(length & 0xFFU),
            static_cast<std::byte>((length >> 8U) & 0xFFU),
            static_cast<std::byte>((length >> 16U) & 0xFFU),
            static_cast<std::byte>(length >> 24U)};
}

// F2: what is no frame, the same for both
void notFrames() {
    auto       over = header(Limit::frameBody + 1);
    W::Request request{};
    CHECK(sameTake<W::Request>(std::span<std::byte const>{over}.first(3)),
          "3 bytes of a long header: needMore");
    CHECK(Frame::take(over, request).error().kind == aglio::TakeErrorKind::tooLong
            && sameTake<W::Request>(over),
          "6145 announced: tooLong once the header is in");
    auto atLimit = header(Limit::frameBody);
    CHECK(Frame::take(atLimit, request).error()
            == (aglio::TakeError{.kind = aglio::TakeErrorKind::needMore, .wanted = 6148}),
          "6144 announced: needMore, the whole frame wanted");

    auto garbage = header(3);
    garbage.insert(garbage.end(), 3, std::byte{0xEE});
    CHECK(Frame::take(garbage, request).error().kind == aglio::TakeErrorKind::malformed
            && sameTake<W::Request>(garbage),
          "a body that is no request: malformed");

    Bytes left;
    CHECK(Reference::append(left, W::Request{.tag = 1, .body = W::Halt{}}), "a Halt fits");
    left.push_back(std::byte{0});
    left[0] = static_cast<std::byte>(std::to_integer<unsigned>(left[0]) + 1U);
    CHECK(Frame::take(left, request).error().kind == aglio::TakeErrorKind::malformed
            && sameTake<W::Request>(left),
          "a byte left over in the body: malformed");

    auto const answer = [] {
        Bytes out;
        static_cast<void>(
          Frame::append(out, W::Answer{.tag = 1, .result = W::Reply{W::Welcome{}}}));
        return out;
    }();
    W::Block block{};
    CHECK(!Frame::take(answer, block) && sameTake<W::Block>(answer), "an answer read as a block");

    W::Access tooMuch{};
    tooMuch.data.assign(Limit::frameBody, std::byte{0});
    Bytes out{std::byte{0x77}};
    CHECK(!Frame::append(out, W::Request{.tag = 1, .body = tooMuch})
            && out == Bytes{std::byte{0x77}},
          "a body over the limit: refused, the buffer as before");

    // a body of exactly Limit::frameBody packs and takes, one byte more packs on neither side
    W::Access  atTheLimit{};
    auto const empty = Frame::packedSize(W::Request{.tag = 1, .body = atTheLimit});
    atTheLimit.data.assign(Frame::frameMost - empty, std::byte{0x5A});
    W::Request const largest{.tag = 1, .body = atTheLimit};
    CHECKF(Frame::packedSize(largest) == Frame::frameMost,
           "a request of %zu bytes",
           Frame::packedSize(largest));
    Bytes viaFraming;
    Bytes viaFrame;
    CHECK(Frame::append(viaFraming, largest) && Reference::append(viaFrame, largest)
            && viaFraming == viaFrame && viaFraming.size() == Frame::frameMost,
          "a 6144-byte body: appended by both, the same bytes");
    W::Request back{};
    CHECK(Frame::take(viaFraming, back) == Frame::frameMost && back == largest
            && sameTake<W::Request>(viaFraming),
          "and taken back whole by both");
    std::get<W::Access>(back.body).data.push_back(std::byte{0});
    Bytes none;
    CHECK(!Frame::append(none, back) && !Reference::append(none, back) && none.empty(),
          "a 6145-byte body: refused by both");
}

// F3
void wanted() {
    Bytes frame;
    CHECK(Frame::append(frame, W::StreamAck{.position = 5}), "a StreamAck");
    for(std::size_t n = 0; n != Frame::headerSize; ++n) {
        CHECKF(Frame::wanted(std::span<std::byte const>{frame}.first(n)) == 4,
               "%zu bytes: the header",
               n);
    }
    for(std::size_t n = Frame::headerSize; n <= frame.size(); ++n) {
        CHECKF(Frame::wanted(std::span<std::byte const>{frame}.first(n)) == 12,
               "%zu bytes: the frame",
               n);
    }
    CHECK(Frame::wanted(header(Limit::frameBody + 1)) == 4,
          "a header take() refuses: the header's size");
}

// F5: three frames through an Inbox over a std::vector, in pieces of every size
void inboxPieces() {
    std::array<W::Request, 3> const sent{
      W::Request{.tag = 1,                                  .body = W::Hello{.client = "a"}},
      W::Request{.tag = 2,                                              .body = W::Status{}},
      W::Request{.tag = 3, .body = W::RttWrite{.ring = 1, .data = Bytes(300, std::byte{3})}}
    };
    Bytes all;
    for(auto const& r : sent) { CHECK(Frame::append(all, r), "fits"); }
    for(std::size_t piece = 1; piece <= all.size(); ++piece) {
        Frame::Inbox<Bytes>     in;
        std::vector<W::Request> got;
        for(std::size_t at = 0; at < all.size(); at += piece) {
            auto const bytes
              = std::span<std::byte const>{all}.subspan(at, std::min(piece, all.size() - at));
            CHECK(in.append(bytes) == bytes.size(), "a vector takes it all");
            while(true) {
                W::Request request{};
                auto const taken = in.take(request);
                if(!taken) {
                    CHECK(taken.error().kind == aglio::TakeErrorKind::needMore,
                          "only ever needMore");
                    break;
                }
                got.push_back(std::move(request));
            }
        }
        if(got.size() != sent.size() || !std::equal(got.begin(), got.end(), sent.begin())) {
            CHECKF(false, "pieces of %zu: the three requests in order", piece);
            return;
        }
    }
}

// R1: Wire's (Rpc's) messages written as the plain structs, every alternative
void rpcBytes() {
    int compared{};
    for(auto const& request : requests()) {
        Bytes wire;
        Bytes rpc;
        CHECK(aglio::encode<std::uint32_t>(wire, request)
                && aglio::encode<std::uint32_t>(
                  rpc,
                  toy::PlainRequest{.tag = request.tag, .body = request.body}),
              "both encode");
        CHECK(wire == rpc, "a request: the same bytes");
        ++compared;
    }
    for(auto const& answer : answers()) {
        Bytes wire;
        Bytes rpc;
        CHECK(aglio::encode<std::uint32_t>(wire, answer)
                && aglio::encode<std::uint32_t>(
                  rpc,
                  toy::PlainAnswer{.tag = answer.tag, .result = answer.result}),
              "both encode");
        CHECK(wire == rpc, "an answer: the same bytes");
        ++compared;
    }
    CHECKF(compared == 35 + 26, "every request and answer (%d)", compared);
    CHECK(R::request(4, W::Status{}) == (R::Request{.tag = 4, .body = W::Status{}}),
          "request(): the tag and body");
}

// R3: what an answer is checked for, in this order, on Wire's Answer (Rpc's) and on a plain struct of its members
template<typename A>
void checks(char const* which) {
    A const status{.tag = 5, .result = W::Reply{W::ProbeStatus{.serial = 77}}};
    auto    reply = R::replyFor<W::Status>(status, 5);
    CHECKF(reply && reply->serial == 77, "%s: the reply", which);
    auto moved = R::replyFor<W::Status>(A{status}, 5);
    CHECKF(moved && moved->serial == 77, "%s: moved out of an rvalue", which);

    auto const otherTag = R::check<W::Status>(status, 6);
    CHECKF(!otherTag && otherTag.error().kind == MismatchKind::otherTag
             && otherTag.error().answered == 5,
           "%s: another tag",
           which);
    A const    refusedOther{.tag    = 9,
                            .result = std::unexpected{Refusal{.why = Failure::busy, .at = 1}}};
    auto const tagFirst = R::check<W::Status>(refusedOther, 6);
    CHECKF(!tagFirst && tagFirst.error().kind == MismatchKind::otherTag
             && tagFirst.error().answered == 9,
           "%s: another tag, also when it is a refusal",
           which);
    auto const refused = R::replyFor<W::Status>(refusedOther, 9);
    CHECKF(!refused && refused.error().kind == MismatchKind::refused
             && refused.error().refusal == (Refusal{.why = Failure::busy, .at = 1}),
           "%s: refused, why and at",
           which);
    auto const otherReply = R::check<W::Halt>(status, 5);
    CHECKF(!otherReply && otherReply.error().kind == MismatchKind::otherReply
             && otherReply.error().answered == 5,
           "%s: another kind of reply",
           which);
    CHECKF(R::check<W::Status>(status, 5).has_value(), "%s: a match", which);
}

void rpcChecks() {
    checks<W::Answer>("Wire's Answer");
    checks<toy::PlainAnswer>("a plain answer");
}

}   // namespace

int main(int    argc,
         char** argv) {
    return uc_log::test::run(argc,
                             argv,
                             {
                               {"sameAsReference", sameAsReference},
                               {      "notFrames",       notFrames},
                               {         "wanted",          wanted},
                               {    "inboxPieces",     inboxPieces},
                               {       "rpcBytes",        rpcBytes},
                               {      "rpcChecks",       rpcChecks},
    });
}
