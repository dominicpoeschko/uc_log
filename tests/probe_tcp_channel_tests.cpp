// uc_log/probe/Client.hpp's TcpChannel on a real connection to this process itself (127.0.0.1, a port the system
// picks): bytes both ways, a read whose deadline is now - a look at what is there, which must hand out what is there
// and never swallow it -, a peer that closes, a port nobody listens on.
//
// No check depends on how long anything takes: where bytes are on their way across the loopback, the look is repeated
// until they are there, and the count of tries only bounds a hang.
#include "support/Check.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/probe/Client.hpp"

#include <array>
#include <boost/asio/buffer.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <thread>
#include <vector>

namespace {

using namespace uc_log::probe;
using namespace std::chrono_literals;
using uc_log::printer::Clock;
namespace asio = boost::asio;

constexpr unsigned tries{100'000};

// A listener on a free port of 127.0.0.1, and the connection a TcpChannel made to it, as its peer has it.
struct Peer {
    asio::io_context        io{};
    asio::ip::tcp::acceptor acceptor{
      io,
      asio::ip::tcp::endpoint{asio::ip::address_v4::loopback(), 0}
    };
    asio::ip::tcp::socket socket{io};

    [[nodiscard]] std::uint16_t port() const { return acceptor.local_endpoint().port(); }

    // the connection is made by the system before anybody accepts it: the channel's constructor returns first
    void accept() { acceptor.accept(socket); }

    void send(std::span<std::byte const> bytes) {
        asio::write(socket, asio::buffer(bytes.data(), bytes.size()));
    }
};

std::vector<std::byte> counting(std::size_t  count,
                                std::uint8_t from) {
    std::vector<std::byte> bytes;
    for(std::size_t i = 0; i != count; ++i) {
        bytes.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(from + i)));
    }
    return bytes;
}

// Looks, with a deadline of now, until `count` bytes have come; what came.
std::vector<std::byte> look(TcpChannel& channel,
                            std::size_t count) {
    std::vector<std::byte>    got;
    std::array<std::byte, 64> chunk{};
    for(unsigned i = 0; i != tries && got.size() < count; ++i) {
        auto const n     = channel.read(chunk, Clock::now());
        auto const bytes = std::span{chunk}.first(n);
        got.insert(got.end(), bytes.begin(), bytes.end());
        if(n == 0) { std::this_thread::yield(); }
    }
    return got;
}

void bothWays() {
    Peer       peer;
    TcpChannel channel{"127.0.0.1", peer.port(), 3000ms};
    peer.accept();

    std::array<std::byte, 64> chunk{};
    CHECK(channel.read(chunk, Clock::now()) == 0, "nothing sent: a look finds nothing");
    CHECK(channel.read(chunk, Clock::now() - 1s) == 0, "nor does one whose deadline has passed");

    auto const first = counting(10, 1);
    peer.send(first);
    auto const blocking = channel.read(chunk, Clock::now() + 10s);
    CHECK(blocking != 0, "bytes sent: a read with time returns when they come");

    // what is there when a look begins is handed out by it - every byte once, none swallowed by a look that came
    // too early
    auto const second = counting(200, 50);
    peer.send(second);
    auto const got = look(channel, first.size() - blocking + second.size());
    auto       all = first;
    all.insert(all.end(), second.begin(), second.end());
    all.erase(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(blocking));
    CHECK(got == all, "looks hand out every byte that was sent, in order");
    CHECK(channel.read(chunk, Clock::now()) == 0, "and then nothing more");

    auto const up = counting(300, 7);
    channel.write(up, Clock::now() + 10s);
    std::vector<std::byte> arrived(up.size());
    asio::read(peer.socket, asio::buffer(arrived.data(), arrived.size()));
    CHECK(arrived == up, "the other way: all of a write arrives");
    CHECK(channel.noDelay(),
          "TCP_NODELAY set: a request behind an unanswered one is not held back");
}

// A peer that reads nothing: a write fails at its deadline, not later.
void writeDeadline() {
    Peer       peer;
    TcpChannel channel{"127.0.0.1", peer.port(), 3000ms};
    peer.accept();
    auto const much   = counting(64 << 20, 3);   // more than both sockets' buffers take
    auto const before = Clock::now();
    bool       failed{};
    try {
        channel.write(much, before + 300ms);
    } catch(LinkError const&) { failed = true; }
    auto const took = Clock::now() - before;
    CHECK(failed, "not taken by the deadline: a LinkError");
    CHECK(took >= 300ms && took < 3s, "at the deadline");
}

void peerGone() {
    Peer       peer;
    TcpChannel channel{"127.0.0.1", peer.port(), 3000ms};
    peer.accept();
    auto const last = counting(5, 9);
    peer.send(last);
    peer.socket.close();
    CHECK(look(channel, last.size()) == last, "what the peer sent before it closed is still read");
    bool gone{};
    try {
        std::array<std::byte, 8> chunk{};
        for(unsigned i = 0; i != tries && !gone; ++i) {
            static_cast<void>(channel.read(chunk, Clock::now()));
        }
    } catch(LinkError const&) { gone = true; }
    CHECK(gone, "then the closed connection is a LinkError");
}

void nobodyListens() {
    std::uint16_t port{};
    {
        Peer const peer;
        port = peer.port();
    }
    bool refused{};
    try {
        TcpChannel const channel{"127.0.0.1", port, 3000ms};
    } catch(LinkError const&) { refused = true; }
    CHECK(refused, "a port nobody listens on: a LinkError, at once");
}

}   // namespace

int main(int    argc,
         char** argv) {
    return uc_log::test::run(argc,
                             argv,
                             {
                               {     "bothWays",      bothWays},
                               {     "peerGone",      peerGone},
                               {"nobodyListens", nobodyListens},
                               {"writeDeadline", writeDeadline},
    });
}
