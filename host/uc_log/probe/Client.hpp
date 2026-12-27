#pragma once
// A client of a Kvasir debug probe (uc_log/probe/Wire.hpp): the preamble and the hello, then requests and their
// answers on the control channel - one at a time, or several sent before the first answer is read - and the blocks of
// the stream channel.
//
// A channel is anything that carries bytes whole and in order (Channel): a TCP connection (TcpChannel), a test's fake
// probe. Every failure is an exception: Refused when the probe says no (the client lives on), LinkError when the
// channel is gone, silent or speaks something else (the client is dead: every later call throws at once).
//
// Not thread safe: one thread owns a Client.
#include "uc_log/detail/Lifetimebound.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/probe/HostWire.hpp"
#include "uc_log/probe/Session.hpp"

#include <boost/asio/buffer.hpp>
#include <boost/asio/connect.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/write.hpp>
#include <boost/system/error_code.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fmt/format.h>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace uc_log::probe {

/// The ports a probe listens on.
inline constexpr std::uint16_t controlPort{15373};
inline constexpr std::uint16_t streamPort{15374};

constexpr std::string_view describe(Failure failure) {
    switch(failure) {
    case Failure::badRequest:  return "the probe does not take this request now";
    case Failure::notAttached: return "the probe has no target attached";
    case Failure::unsupported: return "the probe cannot do this";
    case Failure::busy:        return "the probe cannot do this right now";
    case Failure::noRttBlock:  return "no RTT control block with these buffers at that address";
    case Failure::noAnswer:    return "nothing answers on the target's debug port";
    case Failure::noPower:     return "the target's debug domain does not power up";
    case Failure::wait:        return "the target kept the access waiting";
    case Failure::accessFault: return "the target refused the access";
    case Failure::parity:      return "data damaged on the debug wires";
    case Failure::protocol:    return "the target broke the debug protocol";
    case Failure::timeout:     return "the target did not get there in time";
    case Failure::noReset:
        return "the target answers, but its core shows no reset (is the reset line wired to it?)";
    case Failure::notHalted: return "the core runs";
    case Failure::flash:     return "the flash does not hold what was programmed into it";
    case Failure::flashBusy:
        return "the target's flash part is still busy with an erase or a program from before";
    case Failure::probe:      return "the probe's line driver failed";
    case Failure::badSetting: return "the probe does not take this setting";
    case Failure::store:      return "the probe could not store it";
    case Failure::locked:
        return "the chip's debug is locked: no debug key was given, or not the chip's";
    case Failure::corrupt: return "the bytes did not arrive whole in the target's RAM";
    }
    return "an unknown failure";
}

/// The channel is gone, silent or not a probe's.
struct LinkError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

/// The peer is a probe of another schema: its firmware and this program were built from different texts of Wire.hpp.
struct SchemaMismatch : LinkError {
    using LinkError::LinkError;
};

/// The probe's answer to a request was a refusal.
struct Refused : std::runtime_error {
    Refused(std::string_view what,
            Refusal          refusal)
      : std::runtime_error{fmt::format("{}: {}",
                                       what,
                                       describe(refusal.why))}
      , why{refusal.why}
      , at{refusal.at} {}

    Failure      why;
    std::uint8_t at;
};

/// Bytes whole and in order, both ways.
class Channel {
public:
    Channel()                          = default;
    Channel(Channel const&)            = delete;
    Channel& operator=(Channel const&) = delete;
    virtual ~Channel()                 = default;

    /// All of `bytes`, taken by the peer until `deadline` (the printer's clock); throws LinkError when the peer is
    /// gone, or has not taken them all by then (a peer that stops reading: what was written of them is lost with the
    /// channel).
    virtual void write(std::span<std::byte const>         bytes,
                       uc_log::printer::Clock::time_point deadline) = 0;

    /// At least one byte into `out`, as many as are there; 0: none came until `deadline` (the printer's clock).
    /// Throws LinkError when the peer is gone.
    virtual std::size_t read(std::span<std::byte>               out,
                             uc_log::printer::Clock::time_point deadline) = 0;
};

/// A TCP connection. Its waits are real time.
class TcpChannel final : public Channel {
public:
    TcpChannel(std::string const&        host,
               std::uint16_t             port,
               std::chrono::milliseconds connectTimeout)
      : what_{fmt::format("{}:{}",
                          host,
                          port)} {
        namespace asio = boost::asio;
        boost::system::error_code ec;
        asio::ip::tcp::resolver   resolver{io_};
        auto const                endpoints = resolver.resolve(host, fmt::format("{}", port), ec);
        if(ec) { throw LinkError{fmt::format("{}: {}", what_, ec.message())}; }
        std::optional<boost::system::error_code> result;
        asio::async_connect(
          socket_,
          endpoints,
          [&](boost::system::error_code const& e, asio::ip::tcp::endpoint const&) { result = e; });
        runFor(connectTimeout);
        if(!result) {
            cancel();
            throw LinkError{
              fmt::format("{}: no connection within {} ms", what_, connectTimeout.count())};
        }
        if(*result) { throw LinkError{fmt::format("{}: {}", what_, result->message())}; }
        // requests are small and wait for their answers, and a pipelined flashing sends the next one behind an
        // unanswered one: none waits for an acknowledgement of the one before (Nagle's algorithm, RFC 896)
        socket_.set_option(asio::ip::tcp::no_delay{true}, ec);
        if(ec) { throw LinkError{fmt::format("{}: TCP_NODELAY not set: {}", what_, ec.message())}; }
    }

    void write(std::span<std::byte const>         bytes,
               uc_log::printer::Clock::time_point deadline) override {
        using Clock = uc_log::printer::Clock;
        std::optional<boost::system::error_code> result;
        boost::asio::async_write(
          socket_,
          boost::asio::buffer(bytes.data(), bytes.size()),
          [&](boost::system::error_code const& e, std::size_t) { result = e; });
        auto const now = Clock::now();
        if(deadline > now) {
            runFor(deadline - now);
        } else {
            // a deadline gone already: what the socket takes at once
            io_.restart();
            io_.poll();
        }
        if(!result) {
            // a part may have gone: the stream is not whole any more
            cancel();
            throw LinkError{fmt::format("{}: the peer took {} bytes not until the deadline",
                                        what_,
                                        bytes.size())};
        }
        if(*result) { throw LinkError{fmt::format("{}: {}", what_, result->message())}; }
    }

    /// Whether the connection sends without waiting for the acknowledgement of what it sent before (TCP_NODELAY).
    [[nodiscard]] bool noDelay() const {
        boost::asio::ip::tcp::no_delay option{};
        boost::system::error_code      ec;
        socket_.get_option(option, ec);
        return !ec && option.value();
    }

    std::size_t read(std::span<std::byte>               out,
                     uc_log::printer::Clock::time_point deadline) override {
        using Clock = uc_log::printer::Clock;
        std::optional<boost::system::error_code> result;
        std::size_t                              got{};
        socket_.async_read_some(boost::asio::buffer(out.data(), out.size()),
                                [&](boost::system::error_code const& e, std::size_t n) {
                                    result = e;
                                    got    = n;
                                });
        auto const now = Clock::now();
        if(deadline > now) { runFor(deadline - now); }
        // Not done by the deadline (or the deadline is now: a look at what is there): the read is cancelled, and its
        // handler has run when cancel() returns - with the bytes it had read already (bytes that were there when
        // it began, or came in the same moment as the deadline: they are the caller's), or as aborted.
        if(!result) { cancel(); }
        if(!result || *result == boost::asio::error::operation_aborted) { return 0; }
        if(*result) { throw LinkError{fmt::format("{}: {}", what_, result->message())}; }
        return got;
    }

private:
    template<typename Duration>
    void runFor(Duration timeout) {
        io_.restart();
        io_.run_for(std::chrono::duration_cast<std::chrono::steady_clock::duration>(timeout));
    }

    // the pending operation ended: its handler has run before this returns
    void cancel() {
        boost::system::error_code ec;
        socket_.cancel(ec);
        io_.restart();
        io_.run();
    }

    std::string                  what_;
    boost::asio::io_context      io_{};
    boost::asio::ip::tcp::socket socket_{io_};
};

class Client {
public:
    using W     = HostWire;
    using Clock = uc_log::printer::Clock;

private:
    using Session = ClientSession<W>;
    using Inbox   = Frame::Inbox<std::vector<std::byte>>;

public:
    static constexpr std::chrono::milliseconds defaultTimeout{2000};

    /// The preambles and the hello; `name` is who the probe's other clients are told this one is. Every wait of a
    /// client - for an answer, for the probe to take a request - is on the printer's clock (a test's VirtualTime).
    Client(std::unique_ptr<Channel>  control,
           std::string_view          name,
           std::chrono::milliseconds timeout = defaultTimeout)
      : control_{std::move(control)} {
        try {
            exchangePreamble(*control_, controlIn_, Clock::now() + timeout);
            welcome_ = call(W::Hello{.client = std::string{name.substr(0, Limit::name)}}, timeout);
        } catch(Refused const& e) {
            dead_ = true;
            throw LinkError{fmt::format("the probe refused the hello: {}", e.what())};
        }
    }

    [[nodiscard]] W::Welcome const& welcome() const UC_LOG_LIFETIMEBOUND { return welcome_; }

    /// A request and its answer, the probe taking the request and answering it within `timeout` each. Throws Refused
    /// or LinkError.
    template<typename Request>
    typename Request::Reply call(Request const&            request,
                                 std::chrono::milliseconds timeout = defaultTimeout) {
        auto const tag = send(request, timeout);
        return receive<Request>(tag, timeout);
    }

    /// A request sent without waiting for its answer, taken by the probe within `timeout` (LinkError else): its
    /// answer is taken with receive(), in the order sent.
    template<typename Request>
    std::uint32_t send(Request const&            request,
                       std::chrono::milliseconds timeout = defaultTimeout) {
        requireAlive();
        out_.clear();
        auto const tag = session_.request(out_, request);
        if(!tag) { throw std::logic_error{"a request over the probe protocol's frame limit"}; }
        write(*control_, out_, Clock::now() + timeout);
        return *tag;
    }

    template<typename Request>
    typename Request::Reply receive(std::uint32_t             tag,
                                    std::chrono::milliseconds timeout = defaultTimeout) {
        requireAlive();
        auto const deadline = Clock::now() + timeout;
        while(true) {
            auto const answered = session_.answer<Request>(controlIn_, tag);
            if(answered) { return std::move(session_.reply<Request>()); }
            auto const& error = answered.error();
            switch(error.fault) {
            case SessionFault::needMore:
                if(read(*control_, controlIn_, deadline) == 0) {
                    fail(fmt::format("the probe did not answer within {} ms (request {})",
                                     timeout.count(),
                                     requestName<Request>()));
                }
                continue;
            case SessionFault::refused: throw Refused{requestName<Request>(), error.refusal};
            case SessionFault::otherTag:
                fail(
                  fmt::format("the probe answered request {} where {} was next", error.tag, tag));
            case SessionFault::otherReply:
                fail("the probe answered with another kind of answer than the request has");
            case SessionFault::noRoom:
            case SessionFault::notProtocol:
            case SessionFault::otherSession: break;
            }
            fail("the probe sent what is not a message of the probe protocol");
        }
    }

    /// The stream channel of this client's session: what the probe tells unasked.
    void openStream(std::unique_ptr<Channel>  stream,
                    std::chrono::milliseconds timeout = defaultTimeout) {
        requireAlive();
        stream_             = std::move(stream);
        auto const deadline = Clock::now() + timeout;
        exchangePreamble(*stream_, streamIn_, deadline);
        out_.clear();
        if(!session_.openStream(out_, welcome_.session)) {
            throw std::logic_error{"StreamOpen does not fit a frame"};
        }
        write(*stream_, out_, deadline);
        // the probe says when the stream is this session's: nothing that happens after this call is missed
        while(true) {
            auto const opened = session_.streamOpened(streamIn_);
            if(opened) { return; }
            if(opened.error().fault == SessionFault::otherSession) {
                fail("the probe opened the stream with something else than this session");
            }
            if(opened.error().fault != SessionFault::needMore) { notAMessage(); }
            if(read(*stream_, streamIn_, deadline) == 0) {
                fail(
                  fmt::format("the probe did not open the stream within {} ms", timeout.count()));
            }
        }
    }

    [[nodiscard]] bool hasStream() const { return stream_ != nullptr; }

    /// The bytes of the frame the last block nextBlock() returned came in: where the pump's next block begins in its
    /// stream is that block's position and these (Wire.hpp Block::position counts the frames' bytes).
    [[nodiscard]] std::size_t lastBlockBytes() const { return lastFrame_.size(); }

    /// That frame as the probe sent it.
    [[nodiscard]] std::span<std::byte const> lastBlockFrame() const UC_LOG_LIFETIMEBOUND {
        return lastFrame_;
    }

    /// To the probe, on the stream channel: this client has the pump's block at `position` and every one in front of
    /// it (StreamAck).
    void acknowledge(std::uint64_t position) {
        requireAlive();
        if(!stream_) { throw std::logic_error{"acknowledge() without openStream()"}; }
        out_.clear();
        if(!Session::ack(out_, position)) {
            throw std::logic_error{"StreamAck does not fit a frame"};
        }
        write(*stream_, out_, Clock::now() + defaultTimeout);
    }

    /// The next block of the stream; nullopt: none until `deadline`.
    std::optional<W::Block> nextBlock(Clock::time_point deadline) {
        requireAlive();
        if(!stream_) { throw std::logic_error{"nextBlock() without openStream()"}; }
        while(true) {
            auto const taken
              = session_.nextBlock(streamIn_, [this](std::span<std::byte const> frame) {
                    lastFrame_.assign(frame.begin(), frame.end());
                });
            if(taken) { return std::move(session_.block()); }
            if(taken.error().fault != SessionFault::needMore) { notAMessage(); }
            if(read(*stream_, streamIn_, deadline) == 0) { return std::nullopt; }
        }
    }

private:
    template<typename Request>
    static constexpr std::string_view requestName() {
        if constexpr(std::same_as<Request, W::Hello>) {
            return "hello";
        } else if constexpr(std::same_as<Request, W::Attach>) {
            return "attaching the target";
        } else if constexpr(std::same_as<Request, W::Detach>) {
            return "detaching the target";
        } else if constexpr(std::same_as<Request, W::Access>) {
            return "accessing target memory";
        } else if constexpr(std::same_as<Request, W::Halt>) {
            return "halting the core";
        } else if constexpr(std::same_as<Request, W::Go>) {
            return "resuming the core";
        } else if constexpr(std::same_as<Request, W::CoreStatus>) {
            return "reading the core's state";
        } else if constexpr(std::same_as<Request, W::ReadRegisters>) {
            return "reading core registers";
        } else if constexpr(std::same_as<Request, W::WriteRegister>) {
            return "writing a core register";
        } else if constexpr(std::same_as<Request, W::ClearBreakpoints>) {
            return "clearing the breakpoints";
        } else if constexpr(std::same_as<Request, W::Reset>) {
            return "resetting the target";
        } else if constexpr(std::same_as<Request, W::Transfer>) {
            return "raw transfers";
        } else if constexpr(std::same_as<Request, W::Sequence>) {
            return "a raw sequence";
        } else if constexpr(std::same_as<Request, W::RttOpen>) {
            return "opening RTT on the probe";
        } else if constexpr(std::same_as<Request, W::RttWrite>) {
            return "writing into a down ring";
        } else if constexpr(std::same_as<Request, W::RttDrain>) {
            return "draining the rings";
        } else if constexpr(std::same_as<Request, W::RttClose>) {
            return "closing RTT on the probe";
        } else if constexpr(std::same_as<Request, W::Wait>) {
            return "waiting for a value in the target";
        } else if constexpr(std::same_as<Request, W::ProfileStart>) {
            return "starting a profile";
        } else if constexpr(std::same_as<Request, W::ProfileStop>) {
            return "stopping the profile";
        } else if constexpr(std::same_as<Request, W::FlashBegin>) {
            return "making the flash ready";
        } else if constexpr(std::same_as<Request, W::FlashPlan>) {
            return "planning a unit of the flash";
        } else if constexpr(std::same_as<Request, W::FlashData>) {
            return "sending a sector of the flash";
        } else if constexpr(std::same_as<Request, W::FlashSync>) {
            return "waiting for the flash";
        } else if constexpr(std::same_as<Request, W::FlashVerify>) {
            return "verifying a unit of the flash";
        } else if constexpr(std::same_as<Request, W::FlashEnd>) {
            return "ending the flashing";
        } else if constexpr(std::same_as<Request, W::Settings>) {
            return "reading the probe's settings";
        } else if constexpr(std::same_as<Request, W::SettingsWrite>) {
            return "writing the probe's settings";
        } else if constexpr(std::same_as<Request, W::Reboot>) {
            return "restarting the probe";
        } else if constexpr(std::same_as<Request, W::Health>) {
            return "reading the probe's health";
        } else {
            static_assert(std::same_as<Request, W::Status>);
            return "reading the probe's status";
        }
    }

    void requireAlive() const {
        if(dead_) { throw LinkError{"the connection to the probe is closed"}; }
    }

    [[noreturn]] void fail(std::string const& why) {
        dead_ = true;
        throw LinkError{why};
    }

    [[noreturn]] void notAMessage() {
        fail("the probe sent what is not a message of the probe protocol");
    }

    // The probe's preamble on `channel`, after this client's own.
    void exchangePreamble(Channel&          channel,
                          Inbox&            in,
                          Clock::time_point deadline) {
        write(channel, Session::preamble(), deadline);
        while(true) {
            switch(Session::greet(in)) {
            case Greeting::same: return;
            case Greeting::otherSchema:
                dead_ = true;
                throw SchemaMismatch{
                  "the probe's firmware and this program speak different versions of the probe "
                  "protocol (their Wire.hpp differs): update the probe's firmware or this program "
                  "so that both are built from the same uc_log - a probe takes a new firmware over "
                  "its update protocol (uc_log/probe/Update.hpp) whatever its schema, as long as "
                  "its update protocol is the update tool's; else through the probe's own debug "
                  "port"};
            case Greeting::waiting:
                if(read(channel, in, deadline) == 0) {
                    fail("nothing that answers like a probe (no preamble)");
                }
                continue;
            case Greeting::update:
            case Greeting::foreign: break;
            }
            fail("what answers there is not a Kvasir probe");
        }
    }

    // `bytes` (what `out_` holds) onto `channel`, taken until `deadline`.
    void write(Channel&                   channel,
               std::span<std::byte const> bytes,
               Clock::time_point          deadline) {
        try {
            channel.write(bytes, deadline);
        } catch(LinkError const&) {
            dead_ = true;
            throw;
        }
    }

    // Bytes of `channel` into `in`, as many as came until `deadline`: 0, none.
    std::size_t read(Channel&          channel,
                     Inbox&            in,
                     Clock::time_point deadline) {
        auto const  room = in.writable(readChunk);
        std::size_t n{};
        try {
            n = channel.read(room, deadline);
        } catch(LinkError const&) {
            in.commit(0);
            dead_ = true;
            throw;
        }
        in.commit(n);
        return n;
    }

    static constexpr std::size_t readChunk{4096};

    std::unique_ptr<Channel> control_;
    std::unique_ptr<Channel> stream_{};
    Inbox                    controlIn_{};
    Inbox                    streamIn_{};
    std::vector<std::byte>   out_{};
    Session                  session_{};
    bool                     dead_{};
    W::Welcome               welcome_{};
    std::vector<std::byte>   lastFrame_{};
};

}   // namespace uc_log::probe
