#pragma once
// Requests and their answers over one channel: a request carries a tag and one of the protocol's request bodies, each
// of which names its reply (`using Reply`); its answer carries the tag back and the reply, or the refusal. What an
// answer is checked for, in this order: the tag of the request asked (answers come in the order asked), a reply and no
// refusal, the reply the request names.
//
// No I/O, no heap, no exceptions: the probe's firmware and its clients use the same types. Only the standard library.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <type_traits>
#include <utility>
#include <variant>

namespace uc_log::probe {

/// Why an answer is not the reply to the request asked.
enum class MismatchKind : std::uint8_t {
    otherTag,    // the answer of another request (whatever it says)
    refused,     // the peer said no: `refusal` says why
    otherReply   // the right tag, another kind of reply than the request names
};

template<typename Refusal>
struct Mismatch {
    MismatchKind   kind{};
    std::uint32_t  answered{};   // the answer's tag
    Refusal        refusal{};    // refused
    constexpr bool operator==(Mismatch const&) const = default;
};

/// The reply a request names.
template<typename Req>
using ReplyOf = typename Req::Reply;

namespace Detail {
    template<typename T, typename Variant>
    inline constexpr std::size_t countIn = 0;
    template<typename T, typename... Ts>
    inline constexpr std::size_t countIn<T, std::variant<Ts...>>
      = (std::size_t{std::is_same_v<T, Ts>} + ... + 0);
}   // namespace Detail

template<typename Body, typename Reply, typename Refusal>
struct Rpc {
    using Tag = std::uint32_t;

    struct Request {
        Tag  tag{};   // the answer carries it back
        Body body{};
        bool operator==(Request const&) const = default;
    };

    struct Answer {
        Tag                           tag{};
        std::expected<Reply, Refusal> result{};
        bool                          operator==(Answer const&) const = default;
    };

    using Mismatch = ::uc_log::probe::Mismatch<Refusal>;

    /// Req is one of the request bodies, once, and its reply one of the replies, once.
    template<typename Req>
    static constexpr bool isRequest = [] {
        if constexpr(requires { typename ReplyOf<Req>; }) {
            return Detail::countIn<Req, Body> == 1 && Detail::countIn<ReplyOf<Req>, Reply> == 1;
        } else {
            return false;
        }
    }();

    /// Every request body is a request: each names a reply there is.
    static constexpr bool answersEveryRequest = []<typename... Bs>(std::variant<Bs...> const*) {
        return (isRequest<Bs> && ...);
    }(static_cast<Body const*>(nullptr));

    /// A of this answer's shape: a Tag `tag` and the result exactly - Answer, or another protocol's struct of the same
    /// members (a Wire's own Answer).
    template<typename A>
    static constexpr bool isAnswer = requires(A const& a) {
        requires std::is_same_v<std::remove_cvref_t<decltype(a.tag)>, Tag>;
        requires std::is_same_v<std::remove_cvref_t<decltype(a.result)>,
                                std::expected<Reply, Refusal>>;
    };

    template<typename Req>
        requires isRequest<Req>
    static constexpr Request request(Tag        tag,
                                     Req const& body) {
        return Request{.tag = tag, .body = Body{body}};
    }

    /// Whether `answer` is the reply to the Req asked with `asked`.
    template<typename Req,
             typename A>
        requires(isRequest<Req> && isAnswer<A>)
    static constexpr std::expected<void,
                                   Mismatch>
    check(A const& answer,
          Tag      asked) {
        if(answer.tag != asked) {
            return std::unexpected{
              Mismatch{.kind = MismatchKind::otherTag, .answered = answer.tag, .refusal = {}}
            };
        }
        if(!answer.result) {
            return std::unexpected{
              Mismatch{.kind     = MismatchKind::refused,
                       .answered = answer.tag,
                       .refusal  = answer.result.error()}
            };
        }
        if(!std::holds_alternative<ReplyOf<Req>>(*answer.result)) {
            return std::unexpected{
              Mismatch{.kind = MismatchKind::otherReply, .answered = answer.tag, .refusal = {}}
            };
        }
        return {};
    }

    /// The reply to the Req asked with `asked`, out of `answer` (moved out of an rvalue).
    template<typename Req,
             typename A>
        requires(isRequest<Req> && isAnswer<std::remove_cvref_t<A>>)
    static constexpr std::expected<ReplyOf<Req>,
                                   Mismatch>
    replyFor(A&& answer,
             Tag asked) {
        if(auto const checked = check<Req>(answer, asked); !checked) {
            return std::unexpected{checked.error()};
        }
        auto* const reply = std::get_if<ReplyOf<Req>>(&*answer.result);
        if constexpr(std::is_lvalue_reference_v<A>) {
            return *reply;
        } else {
            return std::move(*reply);
        }
    }
};

}   // namespace uc_log::probe
