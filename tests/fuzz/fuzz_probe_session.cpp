// libFuzzer: a probe's end of a connection (uc_log/probe/Session.hpp) over arbitrary bytes arriving in arbitrary
// pieces, on the probe's own static containers and inbox sizes: a control channel (its sniff, then requests taken
// behind an output-room gate that opens and closes) and a stream channel (its sniff, the StreamOpen, acks). It never
// crashes or hangs; an inbox never holds more than its storage; a greeting once decided stays; noRoom takes nothing;
// needMore wants more than is there; and nothing is taken after notProtocol, the end of the connection.
//
// Input: byte 0 seeds the piece sizes and the gate, odd puts this schema's preamble and a few whole requests first (so
// the fuzzer mutates frames, not only the sniff); the rest is the stream - the same bytes go to both channels.
#include "FuzzChecks.hpp"
#include "uc_log/probe/Session.hpp"
#include "uc_log/probe/Wire.hpp"

#include <cstddef>
#include <cstdint>
#include <kvasir/Util/ContainerFamily.hpp>
#include <kvasir/Util/StaticVector.hpp>
#include <span>
#include <string_view>
#include <vector>

namespace {
using namespace uc_log::probe;
using K = Wire<Kvasir::StaticContainers>;

// a probe's sizes: a whole request and a preamble; a stream's 64 bytes
constexpr std::size_t controlInBytes{Frame::frameMost + Preamble::size};
constexpr std::size_t streamInBytes{64};

template<std::size_t N>
using StaticInbox = Frame::Inbox<Kvasir::StaticVector<std::byte, N>>;

std::vector<std::byte> const& opening() {
    static auto const& bytes = *new std::vector<std::byte>{[] {
        std::vector<std::byte> out;
        auto const             preamble = Preamble::bytes(schemaHash);
        out.insert(out.end(), preamble.begin(), preamble.end());
        static_cast<void>(Frame::append(out, K::Request{.tag = 1, .body = K::Hello{}}));
        static_cast<void>(Frame::append(out, K::Request{.tag = 2, .body = K::Status{}}));
        K::Access access{};
        access.ops.push_back(AccessOp{.kind = AccessKind::read, .address = 0x2000'0000, .size = 4});
        static_cast<void>(Frame::append(out, K::Request{.tag = 3, .body = access}));
        static_cast<void>(Frame::append(out, K::StreamOpen{.session = 1}));
        static_cast<void>(Frame::append(out, K::StreamAck{.position = 7}));
        return out;
    }()};
    return bytes;
}

// outside the call: a request of static containers is several KiB
K::Request request{};

template<typename Inbox>
void checkPending(Inbox const& in,
                  std::size_t  most) {
    if(in.pending().size() > most) {
        uc_log::fuzz::fail("an inbox holds more than its storage", {});
    }
}

void checkError(SessionError const& error,
                std::size_t         pending) {
    if(error.fault == SessionFault::needMore && error.wanted <= pending) {
        uc_log::fuzz::fail("needMore wants no more than is there", {});
    }
}

struct ControlEnd {
    ServerSession<K>::Control   session{};
    StaticInbox<controlInBytes> in{};
    Greeting                    decided{Greeting::waiting};
    bool                        closed{};

    void feed(std::span<std::byte const> piece,
              bool                       room) {
        if(closed) { return; }
        if(in.append(piece) > piece.size()) {
            uc_log::fuzz::fail("append took more than it was given", {});
        }
        checkPending(in, controlInBytes);
        auto const greeting = session.sniff(in);
        if(decided != Greeting::waiting && greeting != decided) {
            uc_log::fuzz::fail("a greeting changed", {});
        }
        decided = greeting;
        if(greeting == Greeting::waiting) { return; }
        if(greeting != Greeting::same) {
            closed = true;   // the probe closes; the update protocol is not this fuzzer's
            return;
        }
        while(true) {
            auto const before = in.pending().size();
            auto const r
              = session.next(in,
                             room ? ServerSession<K>::answerMost : ServerSession<K>::answerMost - 1,
                             request);
            if(r) { continue; }
            if(r.error().fault == SessionFault::noRoom && in.pending().size() != before) {
                uc_log::fuzz::fail("noRoom took bytes", {});
            }
            checkError(r.error(), in.pending().size());
            closed = r.error().fault == SessionFault::notProtocol;
            return;
        }
    }
};

struct StreamEnd {
    ServerSession<K>::Stream   session{};
    StaticInbox<streamInBytes> in{};
    Greeting                   decided{Greeting::waiting};
    bool                       closed{};

    void feed(std::span<std::byte const> piece) {
        if(closed) { return; }
        static_cast<void>(in.append(piece));
        checkPending(in, streamInBytes);
        auto const greeting = session.sniff(in);
        if(decided != Greeting::waiting && greeting != decided) {
            uc_log::fuzz::fail("a greeting changed", {});
        }
        decided = greeting;
        if(greeting == Greeting::waiting) { return; }
        if(greeting != Greeting::same) {
            closed = true;
            return;
        }
        if(!session.session()) {
            auto const opened = session.opening(in);
            if(!opened) {
                checkError(opened.error(), in.pending().size());
                closed = opened.error().fault == SessionFault::notProtocol;
                return;
            }
        }
        while(true) {
            auto const ack = session.nextAck(in);
            if(ack) { continue; }
            checkError(ack.error(), in.pending().size());
            closed = ack.error().fault == SessionFault::notProtocol;
            return;
        }
    }
};

ControlEnd control{};
StreamEnd  stream{};

}   // namespace

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data,
                                      std::size_t         size) {
    if(size == 0) { return 0; }
    std::string_view const input{reinterpret_cast<char const*>(data), size};
    std::uint32_t          seed = static_cast<unsigned char>(input.front());
    std::vector<std::byte> bytes;
    if((seed & 1U) != 0) { bytes = opening(); }
    for(char const c : input.substr(1)) { bytes.push_back(static_cast<std::byte>(c)); }

    control   = ControlEnd{};
    stream    = StreamEnd{};
    auto next = [&] {
        seed = seed * 1'103'515'245U + 12'345U;
        return seed >> 16U;
    };
    std::size_t pos{};
    while(pos < bytes.size()) {
        std::size_t const piece = std::min<std::size_t>(1 + next() % 700, bytes.size() - pos);
        auto const        part  = std::span<std::byte const>{bytes}.subspan(pos, piece);
        control.feed(part, (next() & 3U) != 0);
        stream.feed(part);
        pos += piece;
    }
    return 0;
}
