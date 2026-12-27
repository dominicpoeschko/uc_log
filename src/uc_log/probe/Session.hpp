#pragma once
// Both ends of a probe connection without the connection (uc_log/probe/Wire.hpp): what a client and a probe say and
// read on the control and the stream channel, on bytes the caller carries - sans I/O. The caller writes what lands in
// its output buffer and puts what it reads into an Inbox (Frame::Inbox over its own storage); the sessions keep
// no pointer into either.
//
// No heap of its own, no exceptions, no clock, constexpr: the probe's firmware and the printer use the same code. A
// successful take drops its frame at once - the messages own their bytes - so an inbox of one frame and a preamble takes
// all of the next request while the one before is served.
//
// What a session leaves to its caller: the transport, deadlines, what a request does, a wait's held answer, the update
// protocol after its magic (uc_log/probe/Update.hpp), a CMSIS-DAP route in front of a probe's sniff.

#include "uc_log/detail/Lifetimebound.hpp"
#include "uc_log/probe/Framing.hpp"
#include "uc_log/probe/Rpc.hpp"
#include "uc_log/probe/Update.hpp"
#include "uc_log/probe/Wire.hpp"

#include <aglio/packager.hpp>
#include <aglio/serializer.hpp>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <variant>

namespace uc_log::probe {

/// What the other end's first bytes on a channel are.
enum class Greeting : std::uint8_t {
    waiting,   // not enough of them yet to say
    same,      // a preamble with this schema's hash: messages follow (the preamble consumed)
    update,    // the update protocol's magic (a probe's control channel only; the magic consumed)
    otherSchema,   // a preamble of another schema: the peer is a probe (a client) built from another Wire.hpp
    foreign   // something else
};

/// Why a session took no message.
enum class SessionFault : std::uint8_t {
    needMore,   // not a whole frame yet: `wanted` bytes in all
    noRoom,     // a probe's output has no room for the answer: the request waits in the input
    notProtocol,   // not a frame of this protocol, or one longer than the inbox holds: close the channel
    otherTag,      // a client's answer of another request (`tag`)
    refused,       // the probe refused the request: `refusal`
    otherReply,    // the answer is another kind of reply than the request names
    otherSession   // the stream was opened for another session than asked
};

struct SessionError {
    SessionFault   fault{};
    std::size_t    wanted{};    // needMore
    std::uint32_t  tag{};       // otherTag, refused, otherReply: the answer's
    Refusal        refusal{};   // refused
    constexpr bool operator==(SessionError const&) const = default;
};

namespace Detail {
    struct NotSeen {
        constexpr void operator()(std::span<std::byte const>) const {}
    };

    // The frame at the front of `in` into `message`, dropped from `in` at once; `seen` gets its bytes before.
    template<typename Inbox,
             typename T,
             typename Seen = NotSeen>
    constexpr std::expected<void,
                            SessionError>
    takeFrame(Inbox&      in,
              T&          message,
              Seen const& seen = {}) {
        auto const taken = in.take(message);
        if(!taken) {
            if(taken.error().kind == aglio::TakeErrorKind::needMore) {
                return std::unexpected{
                  SessionError{.fault = SessionFault::needMore, .wanted = taken.error().wanted}
                };
            }
            return std::unexpected{SessionError{.fault = SessionFault::notProtocol}};
        }
        seen(in.pending().first(*taken));
        in.release();
        return {};
    }

    // The preamble at the front of `in` against `own`: consumed when it is the same.
    template<typename Inbox>
    constexpr Greeting greetingOf(Inbox&        in,
                                  std::uint64_t own) {
        auto const bytes = in.pending();
        if(bytes.size() < Preamble::size) { return Greeting::waiting; }
        switch(Preamble::check(bytes.template first<Preamble::size>(), own)) {
        case Preamble::Check::same:        in.consume(Preamble::size); return Greeting::same;
        case Preamble::Check::otherSchema: return Greeting::otherSchema;
        case Preamble::Check::foreign:     break;
        }
        return Greeting::foreign;
    }

    // A session that has not heard a preamble of this schema takes no message.
    constexpr std::expected<void,
                            SessionError>
    requireSame(Greeting heard) {
        if(heard == Greeting::same) { return {}; }
        if(heard == Greeting::waiting) {
            return std::unexpected{
              SessionError{.fault = SessionFault::needMore, .wanted = Preamble::size}
            };
        }
        return std::unexpected{SessionError{.fault = SessionFault::notProtocol}};
    }

    template<typename Refusal>
    constexpr SessionError errorOf(Mismatch<Refusal> const& mismatch) {
        auto const fault = mismatch.kind == MismatchKind::otherTag ? SessionFault::otherTag
                         : mismatch.kind == MismatchKind::refused  ? SessionFault::refused
                                                                   : SessionFault::otherReply;
        return SessionError{.fault   = fault,
                            .wanted  = 0,
                            .tag     = mismatch.answered,
                            .refusal = mismatch.refusal};
    }
}   // namespace Detail

/// A client's end. One a client: its members hold the messages last sent and read (with a probe's static containers
/// several KiB - not a stack's).
template<typename W>
class ClientSession {
public:
    using R   = Rpc<typename W::Body, typename W::Reply, Refusal>;
    using Tag = typename R::Tag;

    static_assert(R::template isAnswer<typename W::Answer>,
                  "W's Answer is no answer of W's replies");

    /// What the client sends first on each channel.
    static constexpr std::array<std::byte,
                                Preamble::size>
    preamble(std::uint64_t own = schemaHash) {
        return Preamble::bytes(own);
    }

    /// The probe's preamble at the front of `in`: waiting below its size, then same (consumed), otherSchema or foreign.
    template<typename Inbox>
    static constexpr Greeting greet(Inbox&        in,
                                    std::uint64_t own = schemaHash) {
        return Detail::greetingOf(in, own);
    }

    /// `body` with the next tag, as a frame behind what `out` holds: the tag. nullopt: over the frame's limit or no
    /// room in `out` - `out` as before, and the tag is not used up.
    template<typename Req,
             typename Buffer>
        requires R::template
    isRequest<Req> constexpr std::optional<Tag> request(Buffer&    out,
                                                        Req const& body) {
        request_.tag = nextTag_;
        request_.body.template emplace<Req>(body);
        if(!Frame::append(out, request_)) { return std::nullopt; }
        return nextTag_++;
    }

    /// The tag the next request() gives.
    [[nodiscard]] constexpr Tag nextTag() const { return nextTag_; }

    /// The next answer at the front of `in`, checked against the Req asked with `asked`; its reply is reply<Req>() then.
    template<typename Req,
             typename Inbox>
        requires R::template
    isRequest<Req> constexpr std::expected<void,
                                           SessionError>
    answer(Inbox& in,
           Tag    asked) {
        if(auto const taken = Detail::takeFrame(in, answer_); !taken) { return taken; }
        if(auto const checked = R::template check<Req>(answer_, asked); !checked) {
            return std::unexpected{Detail::errorOf(checked.error())};
        }
        return {};
    }

    /// The reply of the last answer(), which succeeded for this Req: valid, and movable from, until the next answer().
    template<typename Req>
        requires R::template
    isRequest<Req> [[nodiscard]] constexpr ReplyOf<Req>& reply() {
        return *std::get_if<ReplyOf<Req>>(&*answer_.result);
    }

    /// The stream channel's first message (behind the preamble): it is `session`'s stream.
    template<typename Buffer>
    constexpr bool openStream(Buffer&       out,
                              std::uint16_t session) {
        session_ = session;
        return Frame::append(out, typename W::StreamOpen{.session = session});
    }

    /// The stream's first block at the front of `in`: StreamOpened of the session openStream() named, else
    /// otherSession.
    template<typename Inbox>
    constexpr std::expected<void,
                            SessionError>
    streamOpened(Inbox& in) {
        if(auto const taken = nextBlock(in); !taken) { return taken; }
        auto const* const opened = std::get_if<typename W::StreamOpened>(&block_.body);
        if(opened == nullptr || opened->session != session_) {
            return std::unexpected{SessionError{.fault = SessionFault::otherSession}};
        }
        return {};
    }

    /// The client has the pump's block at `position` and every one in front of it.
    template<typename Buffer>
    static constexpr bool ack(Buffer&       out,
                              std::uint64_t position) {
        return Frame::append(out, typename W::StreamAck{.position = position});
    }

    /// The next block at the front of `in`: block() then.
    template<typename Inbox>
    constexpr std::expected<void,
                            SessionError>
    nextBlock(Inbox& in) {
        return Detail::takeFrame(in, block_);
    }

    /// The same; `frame` is given the bytes the block came in, for the call alone.
    template<typename Inbox,
             typename Seen>
    constexpr std::expected<void,
                            SessionError>
    nextBlock(Inbox&      in,
              Seen const& frame) {
        return Detail::takeFrame(in, block_, frame);
    }

    /// The block the last nextBlock() or streamOpened() read: valid until the next one.
    [[nodiscard]] constexpr typename W::Block& block() UC_LOG_LIFETIMEBOUND { return block_; }

private:
    Tag                 nextTag_{1};
    std::uint16_t       session_{};
    typename W::Request request_{};
    typename W::Answer  answer_{};
    typename W::Block   block_{};
};

/// A probe's end: one Control a control channel, one Stream a stream channel.
template<typename W>
struct ServerSession {
    /// The longest answer frame: what a probe's output needs room for before it takes a request.
    static constexpr std::size_t answerMost = [] {
        if constexpr(aglio::HasMaxSerializedSize<typename W::Answer, Frame::Size>) {
            auto const most = Frame::template maxPackedSize<typename W::Answer>;
            return most < Frame::frameMost ? most : Frame::frameMost;
        } else {
            return Frame::frameMost;
        }
    }();

    class Control {
    public:
        static constexpr std::array<std::byte,
                                    Preamble::size>
        preamble(std::uint64_t own = schemaHash) {
            return Preamble::bytes(own);
        }

        /// What the client's first bytes are: the update's magic (consumed: update), else its preamble (waiting
        /// below its size; same - consumed -, otherSchema, foreign). Once decided it stays.
        template<typename Inbox>
        constexpr Greeting sniff(Inbox&        in,
                                 std::uint64_t own = schemaHash) {
            if(heard_ != Greeting::waiting) { return heard_; }
            auto const opening = update::Opening::matchesPrefix(in.pending());
            if(!opening) { return Greeting::waiting; }   // as far as it came, it may be either
            if(*opening) {
                in.consume(update::Opening::size);
                heard_ = Greeting::update;
            } else {
                heard_ = Detail::greetingOf(in, own);
            }
            return heard_;
        }

        [[nodiscard]] constexpr Greeting heard() const { return heard_; }

        /// The next request at the front of `in` into `into`, if the output has `outRoom` for its answer (noRoom
        /// else, before anything is taken). Before a preamble of this schema: needMore while waiting, else
        /// notProtocol.
        template<typename Inbox>
        constexpr std::expected<void,
                                SessionError>
        next(Inbox&               in,
             std::size_t          outRoom,
             typename W::Request& into) const {
            if(auto const same = Detail::requireSame(heard_); !same) { return same; }
            if(outRoom < answerMost) {
                return std::unexpected{SessionError{.fault = SessionFault::noRoom}};
            }
            return Detail::takeFrame(in, into);
        }

        /// One answer frame behind what `out` holds; false: no room.
        template<typename Buffer>
        static constexpr bool answer(Buffer&                   out,
                                     typename W::Answer const& message) {
            return Frame::append(out, message);
        }

    private:
        Greeting heard_{Greeting::waiting};
    };

    class Stream {
    public:
        static constexpr std::array<std::byte,
                                    Preamble::size>
        preamble(std::uint64_t own = schemaHash) {
            return Preamble::bytes(own);
        }

        /// The client's preamble: waiting below its size; same (consumed), otherSchema or foreign. Once decided it
        /// stays. A stream has no update.
        template<typename Inbox>
        constexpr Greeting sniff(Inbox&        in,
                                 std::uint64_t own = schemaHash) {
            if(heard_ == Greeting::waiting) { heard_ = Detail::greetingOf(in, own); }
            return heard_;
        }

        [[nodiscard]] constexpr Greeting heard() const { return heard_; }

        /// The StreamOpen at the front of `in`: the session it names (kept: session()). Whether the probe has that
        /// session is the caller's to judge.
        template<typename Inbox>
        constexpr std::expected<std::uint16_t,
                                SessionError>
        opening(Inbox& in) {
            if(auto const same = Detail::requireSame(heard_); !same) {
                return std::unexpected{same.error()};
            }
            typename W::StreamOpen open{};
            if(auto const taken = Detail::takeFrame(in, open); !taken) {
                return std::unexpected{taken.error()};
            }
            session_ = open.session;
            return open.session;
        }

        /// The session the StreamOpen named; nullopt before it.
        [[nodiscard]] constexpr std::optional<std::uint16_t> session() const { return session_; }

        /// The next StreamAck at the front of `in`: its position. Before the StreamOpen: notProtocol.
        template<typename Inbox>
        constexpr std::expected<std::uint64_t,
                                SessionError>
        nextAck(Inbox& in) const {
            if(!session_) {
                return std::unexpected{SessionError{.fault = SessionFault::notProtocol}};
            }
            typename W::StreamAck ack{};
            if(auto const taken = Detail::takeFrame(in, ack); !taken) {
                return std::unexpected{taken.error()};
            }
            return ack.position;
        }

        /// One block frame behind what `out` holds; false: no room.
        template<typename Buffer>
        static constexpr bool tell(Buffer&                  out,
                                   typename W::Block const& block) {
            return Frame::append(out, block);
        }

    private:
        Greeting                     heard_{Greeting::waiting};
        std::optional<std::uint16_t> session_{};
    };
};

}   // namespace uc_log::probe
