#pragma once

// Records as a firmware without a loss ledger (LossPolicy::Silent) puts them into its ring: remote_fmt's Printer hands
// the bytes on in pieces of at most its staging size, and a ring in skip mode takes each piece whole or not at all
// (FakeRttBlock::produce, rtt.hpp). At a full ring a record loses a piece and the pieces of others still fit.

#include "remote_fmt/remote_fmt.hpp"
#include "support/FakeRtt.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <vector>

namespace uc_log::test {

struct PieceBackend {
    std::vector<std::vector<std::byte>> pieces;

    void write(std::span<std::byte const> data) { pieces.emplace_back(data.begin(), data.end()); }
};

/// Record `n`, "r <n> ...", as its pieces: more than one, and of the same sizes for every `n`. The format string goes inline: the test is compiled with
/// REMOTE_FMT_USE_CATALOG=false (a host build has no catalog to link).
inline std::vector<std::vector<std::byte>> recordPieces(std::uint32_t n) {
    using namespace sc::literals;
    constexpr auto                    big = std::numeric_limits<std::uint64_t>::max();
    remote_fmt::Printer<PieceBackend> printer{};
    printer.print("r {} {} {} {}"_sc, n, big, big - n, big);
    return printer.getComBackend().pieces;
}

/// What the log shows of it, up to its number.
inline std::string recordText(std::uint32_t n) { return "r " + std::to_string(n) + " "; }

/// Records `from` to `to` (not included) written to up ring 0; the numbers of those that are whole in it.
inline std::vector<std::uint32_t> writeInPieces(FakeRttBlock& rtt,
                                                std::uint32_t from,
                                                std::uint32_t to) {
    std::vector<std::uint32_t> whole;
    for(auto n = from; n != to; ++n) {
        bool all = true;
        for(auto const& piece : recordPieces(n)) { all = rtt.produce(0, piece) && all; }
        if(all) { whole.push_back(n); }
    }
    return whole;
}

/// What cutAtFullRing() left in the ring.
struct CutRing {
    std::size_t fillers;   // records of one piece in front
    std::vector<std::uint32_t>
      whole;   // then those in pieces that are whole; of the next only the first piece
};

/// Fills up ring 0 (empty, `ringSize` bytes) so that it cuts a record: `filler` until there is room for three records in
/// pieces and the first piece of a fourth, and less than one filler more; then records from 0 on. Every piece behind that
/// one is refused.
inline CutRing cutAtFullRing(FakeRttBlock&              rtt,
                             std::size_t                ringSize,
                             std::span<std::byte const> filler) {
    auto const  pieces = recordPieces(0);
    std::size_t record = 0;
    for(auto const& piece : pieces) { record += piece.size(); }
    auto const kept = 3 * record + pieces.front().size();
    CutRing    ring{.fillers = (ringSize - 1 - kept) / filler.size(), .whole = {}};
    for(std::size_t i = 0; i != ring.fillers; ++i) { rtt.produce(0, filler); }
    ring.whole = writeInPieces(rtt, 0, 200);
    return ring;
}

}   // namespace uc_log::test
