// uc_log/probe/Session.hpp: a client's and a probe's end of the connection without the connection. ClientSession
// writes the bytes the protocol spells (counted here by hand) and reads the fake probe as Client does; ServerSession
// serves Client; a client
// on std containers and a probe on the SDK's static ones talk in memory, in pieces of any size, the probe's side without
// a heap; the output-room gate, the inbox that takes all of the next request, the sniff of a channel's first bytes and
// what is no frame. Also the SDK's containers against aglio's capacity concepts (this test links both). Every wait is
// on the printer's virtual clock.
#include "support/Check.hpp"
#include "support/FakeProbe.hpp"
#include "support/ProbeTestClient.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/probe/Client.hpp"
#include "uc_log/probe/HostWire.hpp"
#include "uc_log/probe/Session.hpp"
#include "uc_log/probe/Update.hpp"

#include <aglio/packager.hpp>
#include <aglio/serializer.hpp>
#include <aglio/shape.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <expected>
#include <functional>
#include <kvasir/Util/ContainerFamily.hpp>
#include <kvasir/Util/StaticString.hpp>
#include <kvasir/Util/StaticVector.hpp>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {
// what the static side asks of the heap: counted while `counting` is set
std::atomic<long> allocations{0};
std::atomic<bool> counting{false};
}   // namespace

// The link wraps every global operator new - plain, array, aligned, nothrow - and malloc, calloc, realloc and
// aligned_alloc (-Wl,--wrap=..., tests/CMakeLists.txt): every call of this binary's own code - the test and every
// header it instantiates, the static side among them - comes here first. (A call inside the shared C++ library is not
// seen: --wrap redirects only this link's references. What the static side instantiates is in this binary.)
namespace {
void counted() {
    if(counting.load()) { ++allocations; }
}
}   // namespace

extern "C" {
void* __real__Znwm(std::size_t size);
void* __real__Znam(std::size_t size);
void* __real__ZnwmSt11align_val_t(std::size_t      size,
                                  std::align_val_t align);
void* __real__ZnamSt11align_val_t(std::size_t      size,
                                  std::align_val_t align);
void* __real__ZnwmRKSt9nothrow_t(std::size_t           size,
                                 std::nothrow_t const& tag) noexcept;
void* __real__ZnamRKSt9nothrow_t(std::size_t           size,
                                 std::nothrow_t const& tag) noexcept;
void* __real__ZnwmSt11align_val_tRKSt9nothrow_t(std::size_t           size,
                                                std::align_val_t      align,
                                                std::nothrow_t const& tag) noexcept;
void* __real__ZnamSt11align_val_tRKSt9nothrow_t(std::size_t           size,
                                                std::align_val_t      align,
                                                std::nothrow_t const& tag) noexcept;
void* __real_malloc(std::size_t size);
void* __real_calloc(std::size_t count,
                    std::size_t size);
void* __real_realloc(void*       old,
                     std::size_t size);
void* __real_aligned_alloc(std::size_t align,
                           std::size_t size);

void* __wrap__Znwm(std::size_t size);
void* __wrap__Znam(std::size_t size);
void* __wrap__ZnwmSt11align_val_t(std::size_t      size,
                                  std::align_val_t align);
void* __wrap__ZnamSt11align_val_t(std::size_t      size,
                                  std::align_val_t align);
void* __wrap__ZnwmRKSt9nothrow_t(std::size_t           size,
                                 std::nothrow_t const& tag) noexcept;
void* __wrap__ZnamRKSt9nothrow_t(std::size_t           size,
                                 std::nothrow_t const& tag) noexcept;
void* __wrap__ZnwmSt11align_val_tRKSt9nothrow_t(std::size_t           size,
                                                std::align_val_t      align,
                                                std::nothrow_t const& tag) noexcept;
void* __wrap__ZnamSt11align_val_tRKSt9nothrow_t(std::size_t           size,
                                                std::align_val_t      align,
                                                std::nothrow_t const& tag) noexcept;
void* __wrap_malloc(std::size_t size);
void* __wrap_calloc(std::size_t count,
                    std::size_t size);
void* __wrap_realloc(void*       old,
                     std::size_t size);
void* __wrap_aligned_alloc(std::size_t align,
                           std::size_t size);

void* __wrap__Znwm(std::size_t size) {
    counted();
    return __real__Znwm(size);
}

void* __wrap__Znam(std::size_t size) {
    counted();
    return __real__Znam(size);
}

void* __wrap__ZnwmSt11align_val_t(std::size_t      size,
                                  std::align_val_t align) {
    counted();
    return __real__ZnwmSt11align_val_t(size, align);
}

void* __wrap__ZnamSt11align_val_t(std::size_t      size,
                                  std::align_val_t align) {
    counted();
    return __real__ZnamSt11align_val_t(size, align);
}

void* __wrap__ZnwmRKSt9nothrow_t(std::size_t           size,
                                 std::nothrow_t const& tag) noexcept {
    counted();
    return __real__ZnwmRKSt9nothrow_t(size, tag);
}

void* __wrap__ZnamRKSt9nothrow_t(std::size_t           size,
                                 std::nothrow_t const& tag) noexcept {
    counted();
    return __real__ZnamRKSt9nothrow_t(size, tag);
}

void* __wrap__ZnwmSt11align_val_tRKSt9nothrow_t(std::size_t           size,
                                                std::align_val_t      align,
                                                std::nothrow_t const& tag) noexcept {
    counted();
    return __real__ZnwmSt11align_val_tRKSt9nothrow_t(size, align, tag);
}

void* __wrap__ZnamSt11align_val_tRKSt9nothrow_t(std::size_t           size,
                                                std::align_val_t      align,
                                                std::nothrow_t const& tag) noexcept {
    counted();
    return __real__ZnamSt11align_val_tRKSt9nothrow_t(size, align, tag);
}

void* __wrap_malloc(std::size_t size) {
    counted();
    return __real_malloc(size);
}

void* __wrap_calloc(std::size_t count,
                    std::size_t size) {
    counted();
    return __real_calloc(count, size);
}

void* __wrap_realloc(void*       old,
                     std::size_t size) {
    counted();
    return __real_realloc(old, size);
}

void* __wrap_aligned_alloc(std::size_t align,
                           std::size_t size) {
    counted();
    return __real_aligned_alloc(align, size);
}
}

namespace {

using namespace uc_log::probe;
using namespace std::chrono_literals;
using uc_log::printer::Clock;
using uc_log_test_probe::FakeProbe;
using H         = HostWire;
using K         = Wire<Kvasir::StaticContainers>;
using Bytes     = std::vector<std::byte>;
using HostInbox = Frame::Inbox<Bytes>;

// ---- S1, H3: the SDK's containers as aglio sees them, and the static family's messages
static_assert(aglio::StaticCapacityRange<Kvasir::StaticVector<int,
                                                              4>>);
static_assert(aglio::StaticCapacityRange<Kvasir::StaticString<8>>);
static_assert(!aglio::StaticCapacityRange<std::vector<int>>
              && !aglio::StaticCapacityRange<std::string>);
static_assert(aglio::FixedCapacityBuffer<Kvasir::StaticVector<std::byte,
                                                              8>>);
static_assert(!aglio::FixedCapacityBuffer<std::vector<std::byte>>);
static_assert(K::shape == wireShape && H::shape == wireShape);
static_assert(K::fits && Frame::alwaysFits<K::Request> && Frame::alwaysFits<K::Answer>
              && Frame::alwaysFits<K::Block>);
static_assert(ServerSession<K>::answerMost == Frame::maxPackedSize<K::Answer>
              && ServerSession<K>::answerMost <= Frame::frameMost);
static_assert(ServerSession<H>::answerMost == Frame::frameMost);

// Bytes as the protocol spells them: each value one byte.
template<typename... V>
constexpr Bytes hand(V... values) {
    return Bytes{static_cast<std::byte>(values)...};
}

// The 8 bytes of a 64-bit number, low byte first.
constexpr Bytes le64(std::uint64_t value) {
    Bytes out;
    for(unsigned i = 0; i != 8; ++i) {
        out.push_back(static_cast<std::byte>((value >> (8U * i)) & 0xFFU));
    }
    return out;
}

constexpr Bytes join(Bytes        a,
                     Bytes const& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

// a Hello of tag 1 from "c": the length (10), the tag, index 0, the name's count in 32 bits, 'c'
constexpr Bytes helloC() { return hand(10, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 'c'); }

// "KvProbe\n", then the schema hash low byte first
constexpr Bytes ownPreamble() {
    return join(hand('K', 'v', 'P', 'r', 'o', 'b', 'e', '\n'), le64(schemaHash));
}

// ---- S12: at compile time, a client's first bytes
static_assert([] {
    ClientSession<H> session;
    Bytes            out;
    auto const       tag      = session.request(out, H::Hello{.client = "c"});
    auto const       preamble = ClientSession<H>::preamble();
    return Bytes{preamble.begin(), preamble.end()} == ownPreamble() && tag == 1U && out == helloC()
        && session.nextTag() == 2U;
}());

template<std::size_t N>
std::span<std::byte const> textBytes(char const (&text)[N]) {
    return std::as_bytes(std::span{text}.first(N - 1));
}

template<typename T>
Bytes framed(T const& message) {
    Bytes out;
    CHECK(Frame::append(out, message), "Frame takes it");
    return out;
}

template<typename A>
Bytes bytesOf(A const& array) {
    return Bytes{array.begin(), array.end()};
}

// A channel's bytes into an inbox, as Client reads them: what is there, or nothing until a short deadline.
bool readInto(Channel&   channel,
              HostInbox& in) {
    auto const room = in.writable(4096);
    auto const n    = channel.read(room, Clock::now() + 10ms);
    in.commit(n);
    return n != 0;
}

Greeting greet(Channel&   channel,
               HostInbox& in) {
    channel.write(ClientSession<H>::preamble(), Clock::now() + 1s);
    while(true) {
        auto const greeting = ClientSession<H>::greet(in);
        if(greeting != Greeting::waiting || !readInto(channel, in)) { return greeting; }
    }
}

// A request on `channel` and its answer, as Client's call does.
template<typename Req>
std::expected<void,
              SessionError>
call(ClientSession<H>& session,
     Channel&          channel,
     HostInbox&        in,
     Req const&        request) {
    Bytes      out;
    auto const tag = session.request(out, request);
    CHECK(tag.has_value(), "the request fits");
    channel.write(out, Clock::now() + 1s);
    while(true) {
        auto const answered = session.template answer<Req>(in, tag.value_or(0));
        if(answered || answered.error().fault != SessionFault::needMore || !readInto(channel, in)) {
            return answered;
        }
    }
}

// S2: the bytes a ClientSession writes, as the protocol spells them
void clientBytes() {
    ClientSession<H> session;
    CHECK(bytesOf(ClientSession<H>::preamble()) == ownPreamble(), "the preamble");
    Bytes out;
    CHECK(session.request(out, H::Hello{.client = "t"}) == 1U, "the first tag is 1");
    CHECK(out == hand(10, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 't'),
          "Hello: length, tag, index 0, the name's count and byte");
    out.clear();
    CHECK(session.request(out, H::Status{}) == 2U, "then 2");
    CHECK(out == hand(5, 0, 0, 0, 2, 0, 0, 0, 13), "Status: tag 2, index 13");

    H::Access tooMuch{};
    tooMuch.data.assign(Limit::frameBody, std::byte{0});
    Bytes kept{std::byte{0x33}};
    CHECK(!session.request(kept, tooMuch) && kept == Bytes{std::byte{0x33}},
          "over the limit: nullopt, out as before");
    CHECK(session.nextTag() == 3U, "and no tag used up");
    out.clear();
    CHECK(session.request(out, H::Halt{}) == 3U, "the next request has it");

    out.clear();
    CHECK(session.openStream(out, 3) && out == hand(2, 0, 0, 0, 3, 0),
          "StreamOpen: the session in 16 bits");
    out.clear();
    CHECK(ClientSession<H>::ack(out, 5) && out == join(hand(8, 0, 0, 0), le64(5)),
          "StreamAck: 64 bits");
}

// S3: on today's fake probe, as Client
void onTheFake() {
    {
        FakeProbe        probe;
        Client const     client{probe.control(), "t"};
        FakeProbe        other;
        auto const       channel = other.control();
        ClientSession<H> session;
        HostInbox        in;
        CHECK(greet(*channel, in) == Greeting::same, "the fake's preamble: same");
        CHECK(call(session, *channel, in, H::Hello{.client = "t"}).has_value(), "Hello answered");
        CHECK(session.reply<H::Hello>() == client.welcome(),
              "the Welcome is Client's from an equal fake");
        auto const id = session.reply<H::Hello>().session;
        CHECK(call(session, *channel, in, H::Status{}).has_value()
                && session.reply<H::Status>().serial == other.serial,
              "Status");

        auto const stream = other.stream();
        HostInbox  streamIn;
        CHECK(greet(*stream, streamIn) == Greeting::same, "the stream's preamble");
        Bytes out;
        CHECK(session.openStream(out, id), "StreamOpen fits");
        stream->write(out, Clock::now() + 1s);
        bool opened{};
        while(!opened) {
            auto const r = session.streamOpened(streamIn);
            opened       = r.has_value();
            if(!opened
               && (r.error().fault != SessionFault::needMore || !readInto(*stream, streamIn)))
            {
                break;
            }
        }
        CHECK(opened, "the stream opened for the session");
        out.clear();
        auto const before = other.acknowledgements;
        CHECK(ClientSession<H>::ack(out, 9), "StreamAck fits");
        stream->write(out, Clock::now() + 1s);
        CHECK(other.acknowledgements == before + 1, "the ack arrived");
    }
    {
        FakeProbe probe;
        probe.hash = schemaHash ^ 1U;
        HostInbox in;
        CHECK(greet(*probe.control(), in) == Greeting::otherSchema, "another hash: otherSchema");
    }
    {
        FakeProbe probe;
        probe.notAProbe = true;
        HostInbox in;
        CHECK(greet(*probe.control(), in) == Greeting::foreign, "another magic: foreign");
    }
    {
        // the fake reads its clients through its own ServerSession: a client of another schema is answered nothing
        // on either channel, one that sends what is no frame finds the fake gone
        FakeProbe  probe;
        auto const channel = probe.control();
        HostInbox  in;
        channel->write(Preamble::bytes(schemaHash ^ 1U), Clock::now() + 1s);
        Bytes out;
        CHECK(Frame::append(out, H::Request{.tag = 1, .body = H::Hello{.client = "t"}}), "fits");
        channel->write(out, Clock::now() + 1s);
        CHECK(ClientSession<H>::greet(in) == Greeting::waiting && readInto(*channel, in)
                && ClientSession<H>::greet(in) == Greeting::same && !readInto(*channel, in),
              "another schema's client: the fake's preamble, then nothing");
        auto const stream = probe.stream();
        HostInbox  streamIn;
        stream->write(Preamble::bytes(schemaHash ^ 1U), Clock::now() + 1s);
        out.clear();
        CHECK(Frame::append(out, H::StreamOpen{.session = 1}),
              "fits");   // the control channel above is session 1
        stream->write(out, Clock::now() + 1s);
        CHECK(readInto(*stream, streamIn) && ClientSession<H>::greet(streamIn) == Greeting::same
                && !readInto(*stream, streamIn),
              "and on its stream no StreamOpened");

        FakeProbe  fake;
        auto const control = fake.control();
        control->write(ClientSession<H>::preamble(), Clock::now() + 1s);
        control->write(hand(3, 0, 0, 0, 0xEE, 0xEE, 0xEE), Clock::now() + 1s);
        CHECK(fake.gone, "a frame that is no request: the fake is gone");
    }
    auto const faulty = [](auto&& setUp, auto&& request) {
        FakeProbe        probe;
        auto const       channel = probe.control();
        ClientSession<H> session;
        HostInbox        in;
        static_cast<void>(greet(*channel, in));
        static_cast<void>(call(session, *channel, in, H::Hello{.client = "t"}));
        setUp(probe);
        return call(session, *channel, in, request);
    };
    auto const wrongTag = faulty([](FakeProbe& p) { p.wrongTag = true; }, H::Status{});
    CHECK(!wrongTag && wrongTag.error().fault == SessionFault::otherTag
            && wrongTag.error().tag == 102,
          "wrongTag: otherTag, the tag the fake answered");
    auto const wrongReply = faulty([](FakeProbe& p) { p.wrongReply = true; }, H::Status{});
    CHECK(!wrongReply && wrongReply.error().fault == SessionFault::otherReply,
          "wrongReply: otherReply");
    auto const refused = faulty([](FakeProbe& p) { p.refuseNext = Failure::busy; }, H::Status{});
    CHECK(!refused && refused.error().fault == SessionFault::refused
            && refused.error().refusal == Refusal{.why = Failure::busy},
          "refuseNext: refused, why");
}

// S3b: the stream's first block is StreamOpened of the session openStream() named, or the stream is someone else's
void streamOpenedBy() {
    auto const first = [](H::Block const& block) {
        ClientSession<H> session;
        Bytes            out;
        CHECK(session.openStream(out, 3), "StreamOpen fits");
        HostInbox in;
        auto      frame = framed(block);
        CHECK(in.append(frame) == frame.size(), "a vector takes it");
        return session.streamOpened(in);
    };
    CHECK(first(H::Block{.at = ProbeTime{1}, .position = std::nullopt, .body = H::StreamOpened{3}})
            .has_value(),
          "StreamOpened of session 3: opened");
    auto const other
      = first(H::Block{.at = ProbeTime{1}, .position = std::nullopt, .body = H::StreamOpened{4}});
    CHECK(!other && other.error() == SessionError{.fault = SessionFault::otherSession},
          "StreamOpened of session 4: otherSession");
    auto const data = first(H::Block{.at = ProbeTime{1}, .position = 0, .body = H::RttData{}});
    CHECK(!data && data.error() == SessionError{.fault = SessionFault::otherSession},
          "a first block that is no StreamOpened: otherSession");
}

// ---- S4: a probe in memory on ServerSession<H>, under today's Client
H::Answer handled(H::Request const& request) {
    H::Answer answer{.tag = request.tag, .result = {}};
    if(std::holds_alternative<H::Hello>(request.body)) {
        answer.result = H::Reply{
          H::Welcome{.session = 1, .serial = 42, .run = 7, .build = "served"}
        };
    } else if(std::holds_alternative<H::Status>(request.body)) {
        answer.result = H::Reply{H::ProbeStatus{.serial = 42}};
    } else {
        answer.result = std::unexpected{Refusal{.why = Failure::unsupported}};
    }
    return answer;
}

class Served final : public Channel {
public:
    explicit Served(std::array<std::byte,
                               Preamble::size> preamble,
                    bool                       stream)
      : stream_{stream} {
        out_.insert(out_.end(), preamble.begin(), preamble.end());
    }

    void write(std::span<std::byte const> bytes,
               Clock::time_point) override {
        if(closed_) { throw LinkError{"served: closed"}; }
        CHECK(in_.append(bytes) == bytes.size(), "a vector takes it all");
        stream_ ? serveStream() : serveControl();
    }

    std::size_t read(std::span<std::byte> out,
                     Clock::time_point) override {
        auto const n = std::min(out.size(), out_.size());
        std::copy_n(out_.begin(), n, out.begin());
        out_.erase(out_.begin(), out_.begin() + static_cast<std::ptrdiff_t>(n));
        return n;
    }

    std::vector<std::uint64_t> acks{};

private:
    void serveControl() {
        if(control_.sniff(in_) != Greeting::same) { return; }
        while(true) {
            H::Request request{};
            auto const taken = control_.next(in_, std::numeric_limits<std::size_t>::max(), request);
            if(!taken) {
                closed_ = taken.error().fault == SessionFault::notProtocol;
                return;
            }
            Bytes frame;
            CHECK(ServerSession<H>::Control::answer(frame, handled(request)), "an answer fits");
            out_.insert(out_.end(), frame.begin(), frame.end());
        }
    }

    void serveStream() {
        if(streamSession_.sniff(in_) != Greeting::same) { return; }
        if(!streamSession_.session()) {
            auto const session = streamSession_.opening(in_);
            if(!session) { return; }
            Bytes frame;
            CHECK(ServerSession<H>::Stream::tell(frame,
                                                 H::Block{.at       = ProbeTime{1},
                                                          .position = std::nullopt,
                                                          .body     = H::StreamOpened{*session}}),
                  "StreamOpened fits");
            out_.insert(out_.end(), frame.begin(), frame.end());
        }
        while(auto const ack = streamSession_.nextAck(in_)) { acks.push_back(*ack); }
    }

    bool                      stream_;
    bool                      closed_{};
    HostInbox                 in_{};
    std::deque<std::byte>     out_{};
    ServerSession<H>::Control control_{};
    ServerSession<H>::Stream  streamSession_{};
};

template<typename Exception,
         typename F>
bool throws(F&& f) {
    try {
        std::forward<F>(f)();
    } catch(Exception const&) { return true; } catch(...) {
        return false;
    }
    return false;
}

void underClient() {
    Client client{std::make_unique<Served>(ServerSession<H>::Control::preamble(), false), "t"};
    CHECK(client.welcome().serial == 42 && client.welcome().build == "served",
          "Client's hello on the session");
    CHECK(client.call(H::Status{}).serial == 42, "Status");
    CHECK(throws<Refused>([&] { client.call(H::Halt{}); }), "a refusal: Refused, the client lives");
    CHECK(client.call(H::Status{}).serial == 42, "and asks on");

    auto  stream = std::make_unique<Served>(ServerSession<H>::Stream::preamble(), true);
    auto& served = *stream;
    client.openStream(std::move(stream));
    client.acknowledge(5);
    CHECK(served.acks == std::vector<std::uint64_t>{5},
          "openStream, acknowledge(5): the session reads 5");

    CHECK(
      throws<SchemaMismatch>([&] {
          Client const c{
            std::make_unique<Served>(ServerSession<H>::Control::preamble(schemaHash + 1), false),
            "t"};
      }),
      "a server of another hash: SchemaMismatch");
    std::array<std::byte, Preamble::size> foreign{};
    std::ranges::copy(textBytes("GET / HTTP/1.1\r\n"), foreign.begin());
    CHECK(throws<LinkError>([&] { Client const c{std::make_unique<Served>(foreign, false), "t"}; }),
          "something else: LinkError");
}

// ---- S5, S11: a client on std containers and a probe on static ones, in memory, the probe's side without a heap
struct StaticProbe {
    using Control = ServerSession<K>::Control;

    Control                                                                          control{};
    Frame::Inbox<Kvasir::StaticVector<std::byte, Frame::frameMost + Preamble::size>> in{};
    Kvasir::StaticVector<std::byte, 2 * Frame::frameMost>                            out{};
    K::Request                                                                       request{};
    K::Answer                                                                        answer{};
    std::array<std::byte, Limit::accessBytes>                                        memory{};
    bool                                                                             closed{};

    // a new connection: what the one before left is gone
    void open() {
        control = Control{};
        in.clear();
        out.clear();
        closed              = false;
        auto const preamble = Control::preamble();
        out.insert(out.end(), preamble.begin(), preamble.end());
    }

    // bytes from the client: how many were taken
    std::size_t received(std::span<std::byte const> bytes) {
        auto const taken = in.append(bytes);
        serve();
        return taken;
    }

    // `n` bytes of `out` went to the client
    void sent(std::size_t n) {
        out.erase(out.begin(), std::next(out.begin(), static_cast<std::ptrdiff_t>(n)));
        serve();
    }

    void serve() {
        if(closed || control.sniff(in) != Greeting::same) { return; }
        while(true) {
            auto const taken = control.next(in, out.capacity() - out.size(), request);
            if(!taken) {
                closed = taken.error().fault == SessionFault::notProtocol;
                return;
            }
            handle();
            if(!Control::answer(out, answer)) { closed = true; }
        }
    }

    void handle() {
        answer.tag = request.tag;
        answer.result.emplace();
        if(std::holds_alternative<K::Hello>(request.body)) {
            answer.result->emplace<K::Welcome>(
              K::Welcome{.session = 1,
                         .serial  = 42,
                         .run     = 7,
                         .build   = Kvasir::StaticString<Limit::build>{"static"}});
        } else if(auto const* const access = std::get_if<K::Access>(&request.body)) {
            auto&       accessed = answer.result->emplace<K::Accessed>();
            std::size_t taken{};
            for(auto const& op : access->ops) {
                if(op.kind == AccessKind::write) {
                    std::ranges::copy(std::span{access->data}.subspan(taken, op.size),
                                      memory.begin());
                    taken += op.size;
                } else if(op.kind == AccessKind::read) {
                    auto const read = std::span{memory}.first(op.size);
                    accessed.data.insert(accessed.data.end(), read.begin(), read.end());
                }
            }
        } else if(std::holds_alternative<K::Status>(request.body)) {
            answer.result->emplace<K::ProbeStatus>().serial = 42;
        } else {
            answer.result = std::unexpected{Refusal{.why = Failure::unsupported}};
        }
    }
};

StaticProbe staticProbe{};   // not on the stack: ~23 KB

H::Access fullAccess() {
    H::Access access{};
    access.ops.push_back(
      AccessOp{.kind = AccessKind::write, .address = 0, .size = Limit::accessBytes});
    access.ops.push_back(
      AccessOp{.kind = AccessKind::read, .address = 0, .size = Limit::accessBytes});
    access.data.resize(Limit::accessBytes);
    for(std::size_t i = 0; i != access.data.size(); ++i) {
        access.data[i] = static_cast<std::byte>(i * 7U);
    }
    return access;
}

void mixedFamilies() {
    for(std::size_t const piece : {std::size_t{1}, std::size_t{7}, std::size_t{4096}}) {
        staticProbe.open();
        ClientSession<H> client;
        HostInbox        in;
        Bytes            toProbe;
        auto const       mine = ClientSession<H>::preamble();
        toProbe.insert(toProbe.end(), mine.begin(), mine.end());
        auto const hello  = client.request(toProbe, H::Hello{.client = "mixed"});
        auto const access = client.request(toProbe, fullAccess());
        auto const status = client.request(toProbe, H::Status{});
        CHECK(hello == 1U && access == 2U && status == 3U, "three requests pipelined");

        Bytes fromProbe;   // what the probe sent behind its preamble
        allocations = 0;
        int  answered{};
        bool greeted{};
        for(int turn = 0; turn != 100'000 && answered != 3 && !staticProbe.closed; ++turn) {
            auto const give = std::min(piece, toProbe.size());
            counting        = true;
            auto const took = staticProbe.received(std::span<std::byte const>{toProbe}.first(give));
            counting        = false;
            toProbe.erase(toProbe.begin(), toProbe.begin() + static_cast<std::ptrdiff_t>(took));
            auto const  back  = std::min(piece, staticProbe.out.size());
            auto const  first = std::span{staticProbe.out}.first(back);
            Bytes const bytes{first.begin(), first.end()};
            counting = true;
            staticProbe.sent(back);
            counting = false;
            CHECK(in.append(bytes) == bytes.size(), "a vector takes it all");
            if(!greeted) {
                auto const greeting = ClientSession<H>::greet(in);
                if(greeting == Greeting::waiting) { continue; }
                CHECK(greeting == Greeting::same, "the probe's preamble: same");
                greeted = true;
            }
            fromProbe.insert(fromProbe.end(), bytes.begin(), bytes.end());
            while(answered != 3) {
                auto const r = answered == 0 ? client.answer<H::Hello>(in, 1)
                             : answered == 1 ? client.answer<H::Access>(in, 2)
                                             : client.answer<H::Status>(in, 3);
                if(!r) {
                    CHECKF(r.error().fault == SessionFault::needMore,
                           "pieces of %zu: only needMore",
                           piece);
                    break;
                }
                if(answered == 0) {
                    CHECK(client.reply<H::Hello>().build == "static", "the Welcome");
                } else if(answered == 1) {
                    CHECK(client.reply<H::Access>().data == fullAccess().data,
                          "4096 bytes written, read back");
                } else {
                    CHECK(client.reply<H::Status>().serial == 42, "the Status");
                }
                ++answered;
            }
        }
        CHECKF(answered == 3, "pieces of %zu: all three answered, in order", piece);
        CHECKF(allocations == 0,
               "pieces of %zu: the static side asked the heap %ld times",
               piece,
               allocations.load());
        // the greeting's bytes went in front of the first answer: drop the preamble from what was collected
        Bytes expected;
        for(auto const& a :
            {
              H::Answer{
                        .tag = 1,
                        .result
                        = H::Reply{H::Welcome{.session = 1, .serial = 42, .run = 7, .build = "static"}}},
              H::Answer{.tag = 2,    .result = H::Reply{H::Accessed{.data = fullAccess().data}}        },
              H::Answer{.tag = 3,              .result = H::Reply{H::ProbeStatus{.serial = 42}}        }
        })
        {
            auto const f = framed(a);
            expected.insert(expected.end(), f.begin(), f.end());
        }
        auto const behindPreamble
          = fromProbe.size() >= expected.size()
            ? Bytes{fromProbe.end() - static_cast<std::ptrdiff_t>(expected.size()), fromProbe.end()}
            : Bytes{};
        CHECKF(behindPreamble == expected,
               "pieces of %zu: the probe's bytes are Frame's of the host's answers",
               piece);
    }
}

Bytes requestFrame(K::Request const& request) {
    Bytes out;
    CHECK(Frame::append(out, request), "fits");
    return out;
}

Bytes staticAccessFrame(std::uint32_t tag) {
    Bytes out;
    CHECK(Frame::append(out, H::Request{.tag = tag, .body = fullAccess()}), "fits");
    return out;
}

// S6: no request is taken while the output has no room for its answer
void gate() {
    ServerSession<K>::Control control{};
    HostInbox                 in;
    auto const                preamble = Preamble::bytes(schemaHash);
    static_cast<void>(in.append(preamble));
    CHECK(control.sniff(in) == Greeting::same, "the preamble");
    auto const frame = requestFrame(K::Request{.tag = 1, .body = K::Status{}});
    static_cast<void>(in.append(frame));
    auto const before = Bytes{in.pending().begin(), in.pending().end()};
    K::Request request{};
    auto const short1 = control.next(in, ServerSession<K>::answerMost - 1, request);
    CHECK(!short1 && short1.error().fault == SessionFault::noRoom,
          "one byte short of the longest answer: noRoom");
    CHECK(Bytes(in.pending().begin(), in.pending().end()) == before,
          "and the request waits in the input");
    CHECK(control.next(in, ServerSession<K>::answerMost, request).has_value() && request.tag == 1,
          "room for the longest answer: taken");
    CHECK(in.pending().empty(), "and dropped");
}

// S7: an inbox of one frame and a preamble takes all of the next request while the one before is served
void wholeNextRequest() {
    ServerSession<K>::Control                                                        control{};
    Frame::Inbox<Kvasir::StaticVector<std::byte, Frame::frameMost + Preamble::size>> in;
    auto const preamble = Preamble::bytes(schemaHash);
    auto const first    = staticAccessFrame(1);
    auto const second   = staticAccessFrame(2);
    CHECK(in.append(preamble) == preamble.size() && in.append(first) == first.size(),
          "the first fits");
    CHECK(control.sniff(in) == Greeting::same, "the preamble");
    K::Request request{};
    CHECK(control.next(in, Frame::frameMost, request).has_value() && request.tag == 1, "the first");
    CHECKF(in.append(second) == second.size(), "all %zu bytes of the second taken", second.size());
    CHECK(control.next(in, Frame::frameMost, request).has_value() && request.tag == 2,
          "the second");
}

// S8: what a channel's first bytes are
void sniff() {
    {
        ServerSession<K>::Control control{};
        HostInbox                 in;
        static_cast<void>(in.append(textBytes("KvUp")));
        CHECK(control.sniff(in) == Greeting::waiting, "\"KvUp\": waiting");
        static_cast<void>(in.append(textBytes("dateB")));
        CHECK(control.sniff(in) == Greeting::update, "\"KvUpdate\": the update");
        CHECK(in.pending().size() == 1 && in.pending()[0] == std::byte{'B'},
              "the magic consumed, the rest left");
        CHECK(control.sniff(in) == Greeting::update && control.heard() == Greeting::update,
              "it stays");
    }
    {
        ServerSession<K>::Control control{};
        HostInbox                 in;
        auto const                own = Preamble::bytes(schemaHash);
        static_cast<void>(in.append(std::span{own}.first(15)));
        CHECK(control.sniff(in) == Greeting::waiting, "15 bytes of the preamble: waiting");
        static_cast<void>(in.append(std::span{own}.subspan(15)));
        CHECK(control.sniff(in) == Greeting::same && in.pending().empty(),
              "the preamble: same, consumed");
    }
    {
        // a second preamble behind the first is no frame: its magic read as a length is over the limit - the caller
        // closes, as the probe and the fake do today
        ServerSession<K>::Control control{};
        HostInbox                 in;
        static_cast<void>(in.append(Preamble::bytes(schemaHash)));
        static_cast<void>(in.append(Preamble::bytes(schemaHash)));
        CHECK(control.sniff(in) == Greeting::same, "the first preamble: same");
        K::Request request{};
        CHECK(control.next(in, Frame::frameMost, request).error().fault
                == SessionFault::notProtocol,
              "a second preamble on the control channel: notProtocol");
        CHECK(control.sniff(in) == Greeting::same, "and the greeting stays what it was");
    }
    {
        ServerSession<K>::Stream stream{};
        HostInbox                in;
        static_cast<void>(in.append(Preamble::bytes(schemaHash)));
        static_cast<void>(in.append(Preamble::bytes(schemaHash)));
        CHECK(stream.sniff(in) == Greeting::same, "a stream's first preamble: same");
        auto const opened = stream.opening(in);
        CHECK(!opened && opened.error().fault == SessionFault::notProtocol,
              "a second preamble in place of the StreamOpen: notProtocol");
    }
    {
        ServerSession<K>::Control control{};
        HostInbox                 in;
        static_cast<void>(in.append(Preamble::bytes(schemaHash + 1)));
        CHECK(control.sniff(in) == Greeting::otherSchema, "another hash: otherSchema");
        CHECK(control.sniff(in, schemaHash + 1) == Greeting::otherSchema, "decided: it stays");
        K::Request request{};
        CHECK(control.next(in, Frame::frameMost, request).error().fault
                == SessionFault::notProtocol,
              "and takes no request");
    }
    {
        ServerSession<K>::Control control{};
        HostInbox                 in;
        auto const                get = textBytes("GET / HTTP/1.1\r\n");
        static_cast<void>(in.append(get.first(15)));
        CHECK(control.sniff(in) == Greeting::waiting, "15 bytes of something else: waiting");
        static_cast<void>(in.append(get.subspan(15)));
        CHECK(control.sniff(in) == Greeting::foreign, "16: foreign");
    }
    {
        ServerSession<K>::Stream stream{};
        HostInbox                in;
        static_cast<void>(in.append(textBytes("KvUpdate")));
        CHECK(stream.sniff(in) == Greeting::waiting, "a stream: the update's magic is waiting");
        static_cast<void>(in.append(textBytes("01234567")));
        CHECK(stream.sniff(in) == Greeting::foreign, "and foreign at 16");
        static_cast<void>(in.append(Preamble::bytes(schemaHash)));
        CHECK(stream.sniff(in) == Greeting::foreign, "it stays");
    }
}

Bytes streamStart(std::uint16_t session) {
    Bytes      out;
    auto const preamble = Preamble::bytes(schemaHash);
    out.insert(out.end(), preamble.begin(), preamble.end());
    CHECK(Frame::append(out, K::StreamOpen{.session = session}), "fits");
    return out;
}

Bytes lengthOnly(std::uint32_t length) {
    return {static_cast<std::byte>(length & 0xFFU),
            static_cast<std::byte>((length >> 8U) & 0xFFU),
            static_cast<std::byte>((length >> 16U) & 0xFFU),
            static_cast<std::byte>(length >> 24U)};
}

// a frame whose body is `length` bytes of `fill`
Bytes frameOf(std::uint32_t length,
              std::byte     fill) {
    auto const head = lengthOnly(length);
    Bytes      out(head.size() + length, fill);
    std::ranges::copy(head, out.begin());
    return out;
}

// S9: the stream's StreamOpen and acks
void streamInput() {
    {
        ServerSession<K>::Stream                          stream{};
        Frame::Inbox<Kvasir::StaticVector<std::byte, 64>> in;
        auto                                              bytes = streamStart(3);
        CHECK(Frame::append(bytes, K::StreamAck{.position = 10})
                && Frame::append(bytes, K::StreamAck{.position = 11}),
              "two acks");
        CHECK(in.append(bytes) == bytes.size(), "one piece");
        CHECK(!stream.nextAck(in) && stream.nextAck(in).error().fault == SessionFault::notProtocol,
              "an ack before the StreamOpen: notProtocol");
        CHECK(stream.sniff(in) == Greeting::same, "the preamble");
        CHECK(stream.opening(in) == 3 && stream.session() == 3, "the StreamOpen's session");
        CHECK(stream.nextAck(in) == 10U && stream.nextAck(in) == 11U, "the acks in order");
        auto const more = stream.nextAck(in);
        CHECK(!more && more.error().fault == SessionFault::needMore, "then needMore");
    }
    {
        ServerSession<K>::Stream                          stream{};
        Frame::Inbox<Kvasir::StaticVector<std::byte, 64>> in;
        auto                                              bytes = streamStart(1);
        auto const bad = frameOf(7, std::byte{1});   // a StreamAck is 8 bytes
        bytes.insert(bytes.end(), bad.begin(), bad.end());
        static_cast<void>(in.append(bytes));
        static_cast<void>(stream.sniff(in));
        CHECK(stream.opening(in).has_value(), "opened");
        CHECK(stream.nextAck(in).error().fault == SessionFault::notProtocol,
              "a malformed ack: notProtocol");
    }
    {
        ServerSession<K>::Stream                          stream{};
        Frame::Inbox<Kvasir::StaticVector<std::byte, 64>> in;
        auto                                              bytes = streamStart(1);
        auto                                              big   = lengthOnly(100);
        bytes.insert(bytes.end(), big.begin(), big.end());
        static_cast<void>(in.append(bytes));
        static_cast<void>(stream.sniff(in));
        CHECK(stream.opening(in).has_value(), "opened");
        CHECK(stream.nextAck(in).error().fault == SessionFault::notProtocol,
              "a frame longer than the 64-byte inbox: notProtocol");
    }
}

// S10: what is no request
void notRequests() {
    auto const start = [](ServerSession<K>::Control& control, HostInbox& in) {
        static_cast<void>(in.append(Preamble::bytes(schemaHash)));
        static_cast<void>(control.sniff(in));
    };
    {
        ServerSession<K>::Control control{};
        HostInbox                 in;
        start(control, in);
        auto const over = lengthOnly(Limit::frameBody + 1);
        static_cast<void>(in.append(std::span{over}.first(3)));
        K::Request request{};
        CHECK(control.next(in, Frame::frameMost, request).error().fault == SessionFault::needMore,
              "3 bytes of the header: needMore");
        static_cast<void>(in.append(std::span{over}.subspan(3)));
        CHECK(control.next(in, Frame::frameMost, request).error().fault
                == SessionFault::notProtocol,
              "6145 announced: notProtocol after 4 bytes");
    }
    {
        ServerSession<K>::Control control{};
        HostInbox                 in;
        start(control, in);
        auto const garbage = frameOf(3, std::byte{0xEE});
        static_cast<void>(in.append(garbage));
        K::Request request{};
        auto const r = control.next(in, Frame::frameMost, request);
        CHECK(!r && r.error().fault == SessionFault::notProtocol,
              "a body that is no request: notProtocol");
        CHECK(in.pending().size() == garbage.size(), "left in place: the caller closes");
    }
    {
        ServerSession<K>::Control control{};
        HostInbox                 in;
        K::Request                request{};
        auto const                early = control.next(in, Frame::frameMost, request);
        CHECK(!early
                && early.error()
                     == (SessionError{.fault = SessionFault::needMore, .wanted = Preamble::size}),
              "before the preamble: needMore, the preamble wanted");
    }
}

// S11: a ClientSession on the static family too (what a client on the firmware's containers compiles), without a
// heap either
void staticClient() {
    static ClientSession<K> client;   // ~13 KB of messages: not on the stack
    static Kvasir::StaticVector<std::byte, Frame::frameMost> out;
    counting       = true;
    allocations    = 0;
    auto const tag = client.request(out, K::Status{});
    counting       = false;
    CHECK(tag == 1U && allocations == 0, "a static client's request: no heap");
    // the counter counts every way to the heap: direct calls (a new-expression's pair clang may elide; a call it may
    // not), each pointer kept in a volatile one so that no malloc/free pair is elided either
    auto const counts = [](auto&& allocate, auto&& release) {
        counting    = true;
        allocations = 0;
        void* const volatile kept{allocate()};
        counting = false;
        release(kept);
        return allocations.load() == 1;
    };
    constexpr std::align_val_t wide{64};
    CHECK(counts([] { return ::operator new(1); }, [](void* p) { ::operator delete(p); }),
          "the counter sees operator new");
    CHECK(counts([] { return ::operator new[](1); }, [](void* p) { ::operator delete[](p); }),
          "operator new[]");
    CHECK(
      counts([] { return ::operator new(1, wide); }, [](void* p) { ::operator delete(p, wide); }),
      "aligned operator new");
    CHECK(counts([] { return ::operator new[](1, wide); },
                 [](void* p) { ::operator delete[](p, wide); }),
          "aligned operator new[]");
    CHECK(
      counts([] { return ::operator new(1, std::nothrow); }, [](void* p) { ::operator delete(p); }),
      "nothrow operator new");
    CHECK(counts([] { return ::operator new[](1, std::nothrow); },
                 [](void* p) { ::operator delete[](p); }),
          "nothrow operator new[]");
    CHECK(counts([] { return ::operator new(1, wide, std::nothrow); },
                 [](void* p) { ::operator delete(p, wide); }),
          "aligned nothrow operator new");
    CHECK(counts([] { return ::operator new[](1, wide, std::nothrow); },
                 [](void* p) { ::operator delete[](p, wide); }),
          "aligned nothrow operator new[]");
    // the C allocators through pointers to them: the link wraps the symbol, and its address refers to it as a call
    // does (this code base calls none of them directly: cppcoreguidelines-no-malloc)
    void* (*const cMalloc)(std::size_t){&std::malloc};
    void* (*const cCalloc)(std::size_t, std::size_t){&std::calloc};
    void* (*const cRealloc)(void*, std::size_t){&std::realloc};
    void* (*const cAlignedAlloc)(std::size_t, std::size_t){&std::aligned_alloc};
    void (*const cFree)(void*){&std::free};
    CHECK(counts([&] { return cMalloc(1); }, cFree), "malloc");
    CHECK(counts([&] { return cCalloc(1, 1); }, cFree), "calloc");
    CHECK(counts([&] { return cRealloc(nullptr, 1); }, cFree), "realloc");
    CHECK(counts([&] { return cAlignedAlloc(64, 64); }, cFree), "aligned_alloc");
    CHECK(Bytes(out.begin(), out.end()) == framed(H::Request{.tag = 1, .body = H::Status{}}),
          "the same bytes as the host's");
}

// The tests' shared client (support/ProbeTestClient.hpp) takes frames apart where they stand: an update Data's bytes are
// a view into the caller's buffer, valid while it is - not into a copy gone when frames() returns.
void testClientFrames() {
    namespace Up = uc_log::probe::update;
    using Client = uc_log_test_probe::TestClient<H>;
    std::vector<std::byte> const one(3, std::byte{0x11});
    std::vector<std::byte> const two(5, std::byte{0x22});
    Bytes                        all;
    CHECK(Up::Frame::append(all, Up::Message{Up::Data::of(0, one)})
            && Up::Frame::append(all, Up::Message{Up::Data::of(3, two)}),
          "two Data frames");
    auto const msgs = Client::frames<Up::Message, Up::Frame>(all);
    CHECK(msgs.has_value() && msgs->size() == 2, "both taken");
    if(!msgs || msgs->size() != 2) { return; }
    auto const* const first  = std::get_if<Up::Data>(msgs->data());
    auto const* const second = std::get_if<Up::Data>(&(*msgs)[1]);
    CHECK(first != nullptr && second != nullptr, "each a Data");
    if(first == nullptr || second == nullptr) { return; }
    auto const within = [&](std::span<std::byte const> view) {
        std::span<std::byte const> const whole{all};
        return std::less_equal<>{}(whole.data(), view.data())
            && std::less_equal<>{}(std::to_address(view.end()), std::to_address(whole.end()));
    };
    CHECK(within(first->bytes.bytes) && within(second->bytes.bytes),
          "each Data's bytes inside the caller's buffer");
    CHECK(std::ranges::equal(first->bytes.bytes, one)
            && std::ranges::equal(second->bytes.bytes, two),
          "and they are the data");
    auto const cut = Client::frames<Up::Message, Up::Frame>(std::span{all}.first(all.size() - 1));
    CHECK(!cut.has_value(), "a frame cut short: nullopt");
}

}   // namespace

int main(int    argc,
         char** argv) {
    uc_log::printer::VirtualTime const virtualTime;
    return uc_log::test::run(argc,
                             argv,
                             {
                               {     "clientBytes",      clientBytes},
                               {       "onTheFake",        onTheFake},
                               {  "streamOpenedBy",   streamOpenedBy},
                               {     "underClient",      underClient},
                               {   "mixedFamilies",    mixedFamilies},
                               {            "gate",             gate},
                               {"wholeNextRequest", wholeNextRequest},
                               {           "sniff",            sniff},
                               {     "streamInput",      streamInput},
                               {     "notRequests",      notRequests},
                               {    "staticClient",     staticClient},
                               {"testClientFrames", testClientFrames},
    });
}
