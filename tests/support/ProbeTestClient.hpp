#pragma once

// A probe's client for the tests that drive a probe through its bytes (a probe's core, a fake, a transport in between),
// on uc_log's own session (uc_log/probe/Session.hpp, ClientSession): what the client writes - its preamble, its requests
// with their tags, a stream's StreamOpen and acknowledgements - and what it reads back taken apart frame by frame, as
// the printer's client writes and reads them. No I/O and no checks of its own: the test hands it the bytes it carried
// and judges what comes back with its own harness.
//
// One TestClient is one client: its requests share one run of tags (from 1). W is the client's side of the wire - a
// PC's containers (HostWire.hpp) as a printer has them, or a probe's static ones.
#include "uc_log/probe/Session.hpp"
#include "uc_log/probe/Wire.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace uc_log_test_probe {

template<typename W>
class TestClient {
public:
    using Bytes   = std::vector<std::byte>;
    using Session = uc_log::probe::ClientSession<W>;
    using Tag     = typename Session::Tag;

    /// What a client sends first on either channel.
    static Bytes preamble(std::uint64_t own = uc_log::probe::schemaHash) {
        auto const bytes = Session::preamble(own);
        return Bytes{bytes.begin(), bytes.end()};
    }

    /// What `bytes` - a channel's first bytes from the probe, all of them - are: same only for exactly a preamble of
    /// this schema; waiting while they are fewer than a preamble; otherSchema / foreign.
    static uc_log::probe::Greeting greeting(std::span<std::byte const> bytes,
                                            std::uint64_t own = uc_log::probe::schemaHash) {
        Inbox in{};
        in.append(bytes);
        auto const heard = Session::greet(in, own);
        if(heard == uc_log::probe::Greeting::same && !in.pending().empty()) {
            return uc_log::probe::Greeting::foreign;   // more than a preamble
        }
        return heard;
    }

    /// `body` with the next tag, as the frame the client writes; empty when it is longer than a frame (the tag is
    /// not used up then).
    template<typename Req>
    Bytes request(Req const& body) {
        Bytes out;
        static_cast<void>(session_.request(out, body));
        return out;
    }

    /// The tag of the last request().
    [[nodiscard]] Tag tag() const { return session_.nextTag() - 1; }

    /// The frame that opens the stream channel of `session`, behind the client's preamble.
    Bytes openStream(std::uint16_t session,
                     std::uint64_t own = uc_log::probe::schemaHash) {
        auto out = preamble(own);
        static_cast<void>(session_.openStream(out, session));
        return out;
    }

    /// The acknowledgement of the pump's block at `position` and every one in front of it.
    static Bytes ack(std::uint64_t position) {
        Bytes out;
        static_cast<void>(Session::ack(out, position));
        return out;
    }

    /// Every frame in `bytes`, each a T, one behind the other (F: the frames' kind - the wire's, or the update's).
    /// nullopt: `bytes` are not whole frames of T, to their end. Taken where they stand, never copied: a BytesView in
    /// a T (an update Data's bytes) points into `bytes`, so it is valid as long as the caller's bytes are - pass a
    /// buffer that outlives the result, not a temporary.
    template<typename T,
             typename F = uc_log::probe::Frame>
    static std::optional<std::vector<T>> frames(std::span<std::byte const> bytes) {
        std::vector<T> out;
        while(!bytes.empty()) {
            T          message{};
            auto const taken = F::take(bytes, message);
            if(!taken) { return std::nullopt; }
            out.push_back(message);
            bytes = bytes.subspan(*taken);
        }
        return out;
    }

    /// The answers in `bytes`.
    static std::optional<std::vector<typename W::Answer>>
    answers(std::span<std::byte const> bytes) {
        return frames<typename W::Answer>(bytes);
    }

    /// The one answer that is all of `bytes`; nullopt: none, or more than one.
    static std::optional<typename W::Answer> answer(std::span<std::byte const> bytes) {
        auto const all = answers(bytes);
        if(!all || all->size() != 1) { return std::nullopt; }
        return all->front();
    }

    /// The blocks in `bytes`.
    static std::optional<std::vector<typename W::Block>> blocks(std::span<std::byte const> bytes) {
        return frames<typename W::Block>(bytes);
    }

private:
    using Inbox = uc_log::probe::Frame::Inbox<Bytes>;

    Session session_{};
};

}   // namespace uc_log_test_probe
