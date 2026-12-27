// What a printer that is killed leaves of a probe's stream, and what the next one makes of it: uc_log/probe/Journal.hpp
// (the blocks), PlaceKeeper.hpp (the place, the lock, the catalog's copy) and Replay.hpp (the lines). The case that
// matters is killedAnywhere: printers killed at any step of their work, one behind the other, and every line of the
// log in their files exactly once, in order.
#include "remote_fmt/wire.hpp"
#include "support/Check.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/KilledLog.hpp"
#include "uc_log/printer/RttlogRows.hpp"
#include "uc_log/printer/WrittenLog.hpp"
#include "uc_log/probe/Framing.hpp"
#include "uc_log/probe/HostWire.hpp"
#include "uc_log/probe/Journal.hpp"
#include "uc_log/probe/PlaceKeeper.hpp"
#include "uc_log/probe/Replay.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
namespace fs = std::filesystem;
using namespace uc_log::probe;
using uc_log::printer::WrittenLog;
using W = HostWire;

constexpr std::string_view target{"RP2350_M33_0"};
constexpr std::size_t      rings{2};

fs::path scratch(std::string_view name) {
    auto const dir
      = fs::temp_directory_path() / fmt::format("uc_log_probe_journal_{}_{}", name, ::getpid());
    fs::remove_all(dir);
    fs::create_directories(dir);
    return dir;
}

std::string textOf(fs::path const& file) {
    std::ifstream in{file, std::ios::binary};
    return {std::istreambuf_iterator<char>{in}, {}};
}

void write(fs::path const&  file,
           std::string_view text) {
    std::ofstream out{file, std::ios::binary | std::ios::trunc};
    out << text;
}

std::vector<fs::path> journals(fs::path const& dir) {
    std::vector<fs::path> out;
    for(auto const& e : fs::directory_iterator{dir}) {
        if(e.path().filename().string().contains(".journal.")) { out.push_back(e.path()); }
    }
    std::ranges::sort(out);
    return out;
}

constexpr StreamId stream{.serial = 0xC0FFEE, .run = 1, .token = 0x1'0000'0002};

std::vector<std::byte> bytes(std::size_t count,
                             unsigned    first) {
    std::vector<std::byte> out;
    for(std::size_t i = 0; i != count; ++i) {
        out.push_back(static_cast<std::byte>((first + i) & 0xFFU));
    }
    return out;
}

// ---- the files

// Cut at any byte, the file holds the blocks in front of the cut, whole; a changed byte ends it there.
void tornTail() {
    std::vector<std::byte> whole;
    auto const             header = journalFile::headerLine(stream);
    std::ranges::copy(std::as_bytes(std::span{header}), std::back_inserter(whole));
    std::vector<JournalBlock> blocks;
    std::vector<std::size_t>  ends{whole.size()};
    for(unsigned i = 0; i != 3; ++i) {
        blocks.push_back(JournalBlock{.position = 0x1'0000'0000U + i,
                                      .frame    = bytes(std::size_t{5} + i, 200 + i)});
        journalFile::append(whole, blocks.back().position, blocks.back().frame);
        ends.push_back(whole.size());
    }
    CHECK(journalFile::parse(whole, stream) == std::optional{blocks}, "read back as written");
    bool cut{true};
    bool changed{true};
    for(std::size_t n = 0; n != whole.size(); ++n) {
        auto const inFront  = static_cast<std::ptrdiff_t>(
                                std::ranges::count_if(ends, [n](auto end) { return end <= n; }))
                            - 1;
        auto const expected = inFront < 0
                              ? std::optional<std::vector<JournalBlock>>{}
                              : std::optional<std::vector<JournalBlock>>{std::in_place,
                                                                         blocks.begin(),
                                                                         blocks.begin() + inFront};
        cut      = cut && journalFile::parse(std::span{whole}.first(n), stream) == expected;
        auto bad = whole;
        bad[n] ^= std::byte{0x10};
        changed = changed && journalFile::parse(bad, stream) == expected;
    }
    CHECK(cut, "cut anywhere: the whole blocks in front of the cut");
    CHECK(changed, "a changed byte: the blocks in front of it");
    auto other = stream;
    ++other.token;
    CHECK(!journalFile::parse(whole, other), "another stream's: none");
    // the protocol's hash is in the header: frames another printer's protocol wrote are not read with this one's
    auto       older = whole;
    auto const hash  = fmt::format(" {:016X} ", schemaHash);
    auto const at    = std::ranges::search(older, std::as_bytes(std::span{hash}));
    CHECK(!at.empty(), "the protocol in the header");
    if(!at.empty()) { *std::next(at.begin()) ^= std::byte{1}; }
    CHECK(!journalFile::parse(older, stream), "another protocol's: none");
}

void blocksKept() {
    auto const dir   = scratch("kept");
    auto const place = dir / "probe_place";
    {
        Journal journal;
        journal.begin(place, stream);
        journal.add(10, bytes(4, 0));
        CHECK(journals(dir).empty(), "added: not written yet");
        journal.add(14, bytes(5, 9));
        CHECK(!journal.write(), "written, nothing to say");
        CHECK(journals(dir).size() == 1, "one file");
        // (as a kill leaves it: read while the writer still has it)
        Journal    next;
        auto const blocks = next.open(place, stream);
        CHECK(blocks.size() == 2 && blocks[0].position == 10 && blocks[1].next() == 19
                && blocks[1].frame == bytes(5, 9),
              "both blocks, and where the stream goes on");
        next.add(19, bytes(1, 1));
        CHECK(!next.write() && journals(dir).size() == 2,
              "the next printer's go into a file behind");
        Journal third;
        CHECK(third.open(place, stream).size() == 3, "and the one after it finds all of them");
        third.end(18);
        CHECK(journals(dir).size() == 2, "a place in front of the last block: kept");
        third.end(19);
        CHECK(journals(dir).empty(), "covered: gone with the printer that ends");
    }
    {
        Journal journal;
        journal.begin(place, stream);
        journal.add(10, bytes(4, 0));
        static_cast<void>(journal.write());
    }
    auto other = stream;
    ++other.token;
    Journal next;
    CHECK(next.open(place, other).empty() && journals(dir).empty(),
          "another stream's files: no blocks, removed");
    fs::remove_all(dir);
}

// A stream begun again keeps nothing of what is there, not even its own.
void begunAgain() {
    auto const dir   = scratch("again");
    auto const place = dir / "probe_place";
    {
        Journal journal;
        journal.begin(place, stream);
        journal.add(10, bytes(4, 0));
        static_cast<void>(journal.write());
    }
    Journal next;
    next.begin(place, stream);
    CHECK(journals(dir).empty() && next.size() == 0, "from its beginning: no file");
    fs::remove_all(dir);
}

void copied() {
    auto const dir   = scratch("copied");
    auto const to    = scratch("copied_to");
    auto const place = dir / "probe_place";
    Journal    journal{1000, 100'000};
    journal.begin(place, stream);
    for(std::uint64_t i = 0; i != 30; ++i) {
        journal.add(i * 100, bytes(100, 0));
        static_cast<void>(journal.write());
    }
    CHECK(journals(dir).size() > 1 && journal.copyTo(to / "probe_place"), "every file");
    Journal reader;
    CHECK(reader.open(to / "probe_place", stream).size() == 30, "with every block");
    fs::remove_all(dir);
    fs::remove_all(to);
}

// The rows behind a point of a log file: only whole ones, of the log's own shape, by their channel.
void logFilesTail() {
    auto const        dir  = scratch("tail");
    auto const        file = dir / "a.rttlog";
    std::string const head{"recv_time_utc,channel,b,c,d,e,f,g,h\n"};
    auto const        row = [](unsigned channel) {
        return fmt::format("2000-01-01T00:00:00.000Z,{},f.cpp,1,\"a, b\",info,1 us,text,m\n",
                           channel);
    };
    auto const front = head + row(0);
    auto const whole
      = front + row(1) + "no row\n" + "x,1,1,x\n" + "x,1,1,x,x,x,x,x,x,x\n" + row(1) + row(2);
    auto const torn = row(1).substr(0, 30);
    write(file, whole + torn);
    auto const tail = uc_log::printer::rttlog::tailBehind(file, front.size());
    CHECK((tail.rows == std::map<std::size_t, std::uint64_t>{{1, 2}, {2, 1}}), "the rows behind it");
    CHECK(tail.cut == torn.size() && textOf(file) == whole,
          "the row cut short is out of the file, and told");
    CHECK(uc_log::printer::rttlog::tailBehind(file, whole.size()).rows.empty(),
          "nothing behind the end");
    fs::remove_all(dir);
}

void segments() {
    auto const dir   = scratch("segments");
    auto const place = dir / "probe_place";
    Journal    journal{1000, 100'000};
    journal.begin(place, stream);
    for(std::uint64_t i = 0; i != 50; ++i) {
        journal.add(i * 100, bytes(100, 0));
        static_cast<void>(journal.write());
    }
    auto const all = journals(dir).size();
    CHECK(all >= 5 && all <= 7, "a file of about 1000 bytes each");
    journal.covered(2000);
    auto const left = journals(dir).size();
    CHECK(left < all, "the files the place covers go");
    Journal    reader;
    auto const blocks = reader.open(place, stream);
    CHECK(!blocks.empty() && blocks.front().position <= 2100 && blocks.back().position == 4900,
          "and nothing behind the place with them");
    journal.covered(4900);
    journal.add(5000, bytes(100, 0));
    static_cast<void>(journal.write());
    auto const now = journals(dir);
    CHECK(now.size() == 1, "a log that is written keeps one or two files");
    journal.covered(5000);
    CHECK(journals(dir) == now, "the one written to stays though it is covered: it is not full");
    fs::remove_all(dir);
}

// The place stands still (its log file cannot be written): the files grow to the limit and no further.
void limit() {
    auto const dir   = scratch("limit");
    auto const place = dir / "probe_place";
    Journal    journal{1000, 5000};
    journal.begin(place, stream);
    std::vector<std::string> said;
    auto const               put = [&](std::uint64_t i) {
        journal.add(i * 100, bytes(100, 0));
        if(auto const text = journal.write()) { said.push_back(*text); }
    };
    for(std::uint64_t i = 0; i != 100; ++i) { put(i); }
    std::uintmax_t size{};
    for(auto const& f : journals(dir)) { size += fs::file_size(f); }
    CHECK(size <= 5000 && size > 4500 && size == journal.size(), "full, and not a byte more");
    CHECK(said.size() == 1 && said[0].contains("no more are kept")
            && said[0].contains("the log goes on"),
          "said once");
    journal.covered(3000);
    put(100);
    CHECK(said.size() == 2 && said[1].contains("is written again"), "room again: said, and kept");
    Journal reader;
    CHECK(reader.open(place, stream).back().position == 10'000, "the block behind the gap");
    fs::remove_all(dir);
}

// A write that fails in the middle of a record (the file may not grow: RLIMIT_FSIZE, EFBIG): what was whole stays
// readable, what comes later is readable behind it.
void writeError() {
    auto const dir   = scratch("error");
    auto const place = dir / "probe_place";
    Journal    journal;
    journal.begin(place, stream);
    journal.add(0, bytes(100, 0));
    CHECK(!journal.write(), "a block");
    rlimit before{};
    CHECK(::getrlimit(RLIMIT_FSIZE, &before) == 0, "the file size limit");
    auto const previous = std::signal(SIGXFSZ, SIG_IGN);
    rlimit     tight    = before;
    tight.rlim_cur      = static_cast<rlim_t>(fs::file_size(journals(dir).at(0)) + 50);
    CHECK(::setrlimit(RLIMIT_FSIZE, &tight) == 0, "room for half a block");
    journal.add(100, bytes(100, 0));
    auto const failed = journal.write();
    journal.add(200, bytes(100, 0));
    auto const still = journal.write();
    CHECK(::setrlimit(RLIMIT_FSIZE, &before) == 0, "room again");
    std::signal(SIGXFSZ, previous);
    CHECK(failed && failed->contains("errno") && failed->contains("the log goes on"), "said why");
    CHECK(!still, "once");
    journal.add(300, bytes(100, 0));
    auto const again = journal.write();
    CHECK(again && again->contains("is written again"), "and that it works again");
    Journal    reader;
    auto const blocks = reader.open(place, stream);
    CHECK(blocks.size() == 2 && blocks[0].position == 0 && blocks[1].position == 300,
          "the blocks in front of the error and behind it");
    fs::remove_all(dir);
}

// ---- printers that are killed

struct Killed : std::exception {};

// A log of `rings` rings as the pump tells it: lines (a frame each, its catalog id the line's number) cut into blocks
// anywhere, and boots.
struct World {
    std::vector<JournalBlock>                 blocks{};
    std::array<std::vector<unsigned>, rings>  lines{};   // by ring: the lines that came whole
    uc_log::printer::LogStrings               strings{};
    std::string                               catalog{};   // the text those strings stand in
    unsigned                                  next{};
    std::uint32_t                             session{1};
    std::uint32_t                             epoch{2};
    static constexpr std::uint64_t            firstBuild{0x1122'3344'5566'7788U};
    std::uint64_t                             build{firstBuild};   // the id of the image that boots
    std::array<std::vector<std::byte>, rings> waiting{};
    std::array<std::uint32_t, rings>          offset{};
    std::uint64_t                             position{};

    void add(decltype(W::Block::body) body) {
        W::Block               block{.at = {}, .position = position, .body = std::move(body)};
        std::vector<std::byte> frame;
        if(!Frame::append(frame, block)) { throw std::runtime_error{"a block that fits no frame"}; }
        blocks.push_back(JournalBlock{.position = position, .frame = frame});
        position += frame.size();
    }

    // boot `count`, which had logged as its session began
    [[nodiscard]] BootWords words(std::uint32_t count) const {
        auto const logged = (count << 16U) | (epoch & 0xFFFFU);
        return {.logged = logged, .check = ~logged, .build = build};
    }

    void begin() {
        add(W::RttSession{.number = session,
                          .epoch  = epoch,
                          .fenced = true,
                          .boots  = words(session)});
        offset = {};
    }

    void line(std::size_t ring) {
        auto const id                                   = next++;
        strings.strings[static_cast<std::uint16_t>(id)] = fmt::format("line {}\x1e", id);
        for(auto const b : {remote_fmt::protocol::startMarker,
                            static_cast<std::byte>(id & 0xFFU),
                            static_cast<std::byte>(id >> 8U),
                            remote_fmt::protocol::endMarker})
        {
            waiting[ring].push_back(b);
        }
        lines[ring].push_back(id);
    }

    void tell(std::size_t ring,
              std::size_t count) {
        auto&      from = waiting[ring];
        auto const n    = std::min(count, from.size());
        if(n == 0) { return; }
        auto const end = from.begin() + static_cast<std::ptrdiff_t>(n);
        add(W::RttData{
          .ring   = static_cast<std::uint8_t>(ring),
          .epoch  = epoch,
          .offset = offset[ring],
          .data   = {from.begin(), end},
          .more   = n != from.size()
        });
        offset[ring] += static_cast<std::uint32_t>(n);
        from.erase(from.begin(), end);
    }

    // the lines not told whole go with the boot
    void boot() {
        for(std::size_t ring = 0; ring != rings; ++ring) {
            auto const cut = (waiting[ring].size() + 3) / 4;
            lines[ring].resize(lines[ring].size() - cut);
            waiting[ring].clear();
        }
        add(W::RttEvent{.what = RttChange::reinit, .ring = 0, .bytes = 0});
        ++session;
        epoch += 2;
        begin();
    }

    static World make(std::uint32_t seed,
                      unsigned      steps,
                      unsigned      boots) {
        std::mt19937 random{seed};
        World        w;
        w.begin();
        for(unsigned i = 0; i != steps; ++i) {
            auto const ring = random() % rings;
            for(auto n = random() % 4; n != 0; --n) { w.line(ring); }
            w.tell(random() % rings, 1 + (random() % 23));
            if(boots != 0 && random() % (steps / boots) == 0) { w.boot(); }
        }
        for(std::size_t ring = 0; ring != rings; ++ring) { w.tell(ring, 1'000); }
        w.catalog = fmt::format("the catalog of world {}", seed);
        return w;
    }
};

// A printer, its threads made steps of one: blocks received, decoded, merged (a channel's lines in order, the channels
// in any), written to its .rttlog in fences, with the place behind each. Every step may be the last: `left` counts
// down to a kill.
class Printer {
public:
    struct Fence {
        std::uint64_t                            number{};
        std::array<std::uint64_t, rings>         appended{};
        std::vector<uc_log::printer::Unfinished> carry{};
    };

    Printer(fs::path const&    dir,
            std::string_view   name,
            World const& world UC_LOG_LIFETIMEBOUND,
            std::uint32_t      seed,
            int                left)
      : world_{world}
      , random_{seed}
      , left_{left}
      , file_{dir
              / fmt::format("{}.rttlog",
                            name)}
      , keeper_{dir / "probe_place",
                std::string{target},
                600,
                1'000'000} {
        write(file_, "recv_time_utc,channel,file,line,function,level,uc_time,message,module\n");
    }

    // until it is killed (false) or every block is written (true)
    bool run() {
        try {
            uc_log::printer::KilledLog const log{
              .entry =
                [this](std::size_t channel, std::string_view message, auto const&) {
                    line(channel, message);
                    if(random_() % 3 == 0) { merge(); }
                },
              .writeAll = [this] { return std::optional{writeAll()}; },
              .strings
              = [this](fs::path const& file) -> std::optional<uc_log::printer::LogStrings> {
                  if(textOf(file) != world_.catalog) { return std::nullopt; }
                  return world_.strings;
              },
              .wrong    = [this](std::string_view m, auto) { trouble.emplace_back(m); },
              .say      = [this](std::string_view m) { said.emplace_back(m); },
              .sayError = [this](std::string_view m) { trouble.emplace_back(m); }};
            replayKilled(keeper_, log);
            KeptPlace place{
              .serial   = 1,
              .run      = 1,
              .token    = 77,
              .between  = true,
              .handed   = std::vector<std::uint32_t>(rings),
              .more     = std::vector<std::uint8_t>(rings),
              .image    = BootImage{.epoch = 2, .build = World::firstBuild},
              .logRings = {         0,                          1}
            };
            auto const kept = keeper_.takeFile();
            if(kept && kept->has_value()) { place = **kept; }
            if(kept && !kept->has_value()) { trouble.push_back(kept->error()); }
            place.strings = keeper_.keepStrings(world_.catalog);
            step();
            auto const begins = place;
            keeper_.begin(begins, writeAll());
            Replay live{place, {}, world_.strings, log};
            for(auto const& block : world_.blocks) {
                if(place.had && block.position <= *place.had) { continue; }
                receive(block, live);
            }
            static_cast<void>(writeAll());
            return true;
        } catch(Killed const&) { return false; }
    }

    std::vector<std::string> trouble{};
    std::vector<std::string> said{};

private:
    // the kill falls here
    void step() {
        if(left_-- == 0) { throw Killed{}; }
    }

    void receive(JournalBlock const& block,
                 Replay&             live) {
        keeper_.received(block.position, block.frame);
        if(random_() % 3 != 0) {
            step();
            keeper_.journal();
        } else {
            keeper_.journal();
            step();
        }
        // (the probe is told of it here)
        static_cast<void>(live.take(block));
        auto const place = live.place();
        fences_.push_back(
          Fence{.number = keeper_.snapshot(place), .appended = appended_, .carry = place.carry});
        for(auto n = random_() % 4; n != 0; --n) { merge(); }
        if(auto const failed = keeper_.takeTrouble()) { trouble.push_back(*failed); }
    }

    void line(std::size_t      channel,
              std::string_view message) {
        waiting_.at(channel).push_back(fmt::format("t,{},f,1,f,info,0,{},m\n", channel, message));
        ++appended_.at(channel);
    }

    // one line out of the merge, and the fences it was the last for
    void merge() {
        auto const ring = random_() % rings;
        if(!waiting_[ring].empty()) { rowOf(ring); }
        runFences();
    }

    void rowOf(std::size_t ring) {
        rows_ += waiting_[ring].front();
        waiting_[ring].pop_front();
        ++handedOut_[ring];
    }

    void runFences() {
        while(
          !fences_.empty()
          && std::ranges::equal(fences_.front().appended, handedOut_, std::ranges::less_equal{}))
        {
            auto const fence = std::move(fences_.front());
            fences_.pop_front();
            uc_log::printer::LineCounts ahead;
            for(std::size_t ring = 0; ring != rings; ++ring) {
                if(handedOut_[ring] != fence.appended[ring]) {
                    ahead[ring] = handedOut_[ring] - fence.appended[ring];
                }
            }
            flush();
            step();
            keeper_.written(fence.number, fence.carry, stands(ahead));
            step();
        }
    }

    // the rows into the file; a kill may leave part of them, cut anywhere
    void flush() {
        std::ofstream out{file_, std::ios::binary | std::ios::app};
        if(left_ == 0) { out << rows_.substr(0, random_() % (rows_.size() + 1)); }
        step();
        out << rows_;
        rows_.clear();
    }

    WrittenLog writeAll() {
        for(std::size_t ring = 0; ring != rings; ++ring) {
            while(!waiting_[ring].empty()) { rowOf(ring); }
        }
        runFences();
        flush();
        return stands({});
    }

    [[nodiscard]] WrittenLog stands(uc_log::printer::LineCounts ahead) const {
        return {.file = file_, .size = fs::file_size(file_), .ahead = std::move(ahead)};
    }

    World const&                               world_;
    std::mt19937                               random_;
    int                                        left_;
    fs::path                                   file_;
    PlaceKeeper                                keeper_;
    std::array<std::deque<std::string>, rings> waiting_{};
    std::array<std::uint64_t, rings>           appended_{};
    std::array<std::uint64_t, rings>           handedOut_{};
    std::deque<Fence>                          fences_{};
    std::string                                rows_{};
};

// by ring: the lines in the log files, in the files' order
std::array<std::vector<unsigned>,
           rings>
linesIn(fs::path const& dir) {
    namespace rttlog = uc_log::printer::rttlog;
    std::vector<fs::path> files;
    for(auto const& e : fs::directory_iterator{dir}) {
        if(e.path().extension() == ".rttlog") { files.push_back(e.path()); }
    }
    std::ranges::sort(files);
    std::array<std::vector<unsigned>, rings> out;
    for(auto const& file : files) {
        std::ifstream in{file};
        std::string   row;
        while(std::getline(in, row)) {
            auto const f = rttlog::fields(row);
            if(rttlog::isHeader(row) || !f || f->size() != rttlog::columnCount) { continue; }
            auto const& channel = rttlog::at(*f, rttlog::Column::channel);
            auto const& message = rttlog::at(*f, rttlog::Column::message);
            out.at(static_cast<std::size_t>(std::stoul(channel)))
              .push_back(static_cast<unsigned>(std::stoul(message.substr(5))));
        }
    }
    return out;
}

// Printers one behind the other on one log, each killed behind a few steps - in front of the journal's write, behind
// it, in a write of the log file, before and behind the place's, while it writes what the one before left - until one
// comes to the end: every line exactly once, in its ring's order.
void killedAnywhere() {
    auto const  dir = scratch("killed");
    std::size_t kills{};
    std::size_t recovered{};
    for(std::uint32_t seed = 0; seed != 400; ++seed) {
        fs::remove_all(dir);
        fs::create_directories(dir);
        auto const   world = World::make(seed, 60, seed % 3);
        std::mt19937 random{seed};
        bool         done{};
        std::string  trouble;
        for(unsigned n = 0; !done; ++n) {
            // (longer lives later, so that it comes to an end)
            auto const life = static_cast<int>(random() % (20 + 10 * n));
            Printer    printer{dir, fmt::format("{:04}", n), world, seed * 1000 + n, life};
            done = printer.run();
            kills += done ? 0U : 1U;
            recovered += printer.said.size();
            for(auto const& t : printer.trouble) { trouble += t + "\n"; }
        }
        CHECKF(trouble.empty(), "seed %u: nothing to report: %s", seed, trouble.c_str());
        auto const got = linesIn(dir);
        CHECKF(got == world.lines,
               "seed %u: every line once, in order (%zu and %zu of %zu and %zu)",
               seed,
               got[0].size(),
               got[1].size(),
               world.lines[0].size(),
               world.lines[1].size());
        CHECKF(journals(dir).empty(), "seed %u: no journal behind a printer that ended", seed);
    }
    CHECKF(kills > 1000 && recovered > 300,
           "%zu kills, %zu of them with lines left",
           kills,
           recovered);
    fs::remove_all(dir);
}

// What replayKilled() makes of a world's first `count` blocks in the journal, the place in front of them.
struct Left {
    std::vector<JournalBlock>                rest{};   // the blocks left to the source
    std::vector<std::string>                 said{};
    std::vector<std::string>                 errors{};
    std::array<std::vector<unsigned>, rings> lines{};
    std::vector<std::size_t> writtenAt{};   // the lines given when all of them had to be written
    std::optional<KeptPlace> place{};
};

// What the next printer makes of what stands in `dir`.
Left replayLeft(World const&    world,
                fs::path const& dir) {
    Left        left;
    PlaceKeeper keeper{dir / "probe_place", std::string{target}};
    replayKilled(keeper,
                 uc_log::printer::KilledLog{
                   .entry =
                     [&](std::size_t channel, std::string_view m, auto const&) {
                         left.lines.at(channel).push_back(
                           static_cast<unsigned>(std::stoul(std::string{m.substr(5)})));
                         uc_log::printer::Clock::sleep_for(
                           std::chrono::seconds{20});   // a slow one
                     },
                   .writeAll =
                     [&] {
                         left.writtenAt.push_back(left.lines[0].size() + left.lines[1].size());
                         return std::optional{WrittenLog{}};
                     },
                   .strings  = [&](fs::path const&) { return std::optional{world.strings}; },
                   .wrong    = [&](std::string_view m, auto) { left.errors.emplace_back(m); },
                   .say      = [&](std::string_view m) { left.said.emplace_back(m); },
                   .sayError = [&](std::string_view m) { left.errors.emplace_back(m); }});
    if(auto const kept = keeper.takeFile(); kept && *kept) { left.place = **kept; }
    left.rest = keeper.takeRest();
    CHECK(keeper.takeRest().empty(), "handed over once");
    return left;
}

Left replayOf(World const&                     world,
              fs::path const&                  dir,
              std::vector<JournalBlock> const& blocks,
              bool                             withStrings = true,
              std::optional<std::uint64_t>     toldUpTo    = {}) {
    {
        PlaceKeeper keeper{dir / "probe_place", std::string{target}};
        static_cast<void>(keeper.takeFile());
        KeptPlace const place{
          .serial   = 1,
          .run      = 1,
          .token    = 77,
          .next     = 0,
          .said     = toldUpTo,
          .between  = true,
          .handed   = {         0,                          0},
          .more     = {         0,                          0},
          .strings  = keeper.keepStrings(world.catalog),
          .image    = BootImage{.epoch = 2, .build = World::firstBuild},
          .logRings = {         0,                          1}
        };
        keeper.begin(place, WrittenLog{});
        for(auto const& b : blocks) { keeper.received(b.position, b.frame); }
        keeper.journal();
        CHECK(!keeper.takeTrouble(), "the journal is written");
    }
    if(!withStrings) {
        for(auto const& e : fs::directory_iterator{dir}) {
            if(e.path().filename().string().contains(".strings.")) { write(e.path(), "another"); }
        }
    }
    return replayLeft(world, dir);
}

// The catalog's copy is not the one the place names: nothing decoded, said with the bytes, and the log goes on behind.
void ofAnotherImage() {
    auto const dir   = scratch("image");
    auto const world = World::make(1, 20, 0);
    auto const left  = replayOf(world, dir, world.blocks, false);
    CHECK(left.lines[0].empty() && left.lines[1].empty() && left.said.empty(), "no line of it");
    CHECK(left.errors.size() == 1
            && left.errors[0].contains(fmt::format("{} bytes", world.position)),
          "said, with the bytes");
    CHECK(left.place && left.place->had == world.blocks.back().position
            && left.place->next == world.position,
          "the place behind it");
    fs::remove_all(dir);
    // killed inside a boot that went by without a line, of an image nobody had the strings of: the strings the place
    // names are an older boot's
    World inside;
    inside.line(0);
    inside.tell(0, 100);
    inside.boot();
    auto const begins = inside.blocks.size() - 1;
    inside.line(0);
    inside.tell(0, 100);
    KeptPlace place{
      .serial   = 1,
      .run      = 1,
      .token    = 77,
      .next     = 0,
      .epoch    = 2,
      .fenced   = true,
      .between  = false,
      .boots    = BootWords{.logged = 1, .check = 0, .build = 0x77},
      .handed   = {0, 0},
      .more     = {0, 0},
      .image    = BootImage{.epoch = 2, .build = World::firstBuild},
      .logRings = {0, 1}
    };
    fs::create_directories(dir);
    {
        PlaceKeeper keeper{dir / "probe_place", std::string{target}};
        static_cast<void>(keeper.takeFile());
        place.strings = keeper.keepStrings(inside.catalog);
        keeper.begin(place, WrittenLog{});
        for(auto const& b : inside.blocks) { keeper.received(b.position, b.frame); }
        keeper.journal();
    }
    auto const skipped = replayLeft(inside, dir);
    CHECK(skipped.lines[0].empty() && skipped.errors.size() == 1, "no line of it, said");
    CHECK(skipped.rest.size() == 2
            && skipped.rest.front().position == inside.blocks[begins].position,
          "the boot behind it is the source's");
    place.between = true;
    CHECK(place.stringsFit(), "between two boots the strings are only a name");
    fs::remove_all(dir);
}

// A block the journal could not take: how much is missing is said, the lines behind it are there.
void gap() {
    auto const dir = scratch("gap");
    World      world;
    world.begin();
    for(unsigned i = 0; i != 3; ++i) {
        world.line(0);
        world.tell(0, 4);
    }
    auto       blocks  = world.blocks;
    auto const missing = blocks[2];
    blocks.erase(blocks.begin() + 2);
    auto const left = replayOf(world, dir, blocks);
    CHECK(left.lines[0] == std::vector<unsigned>({0, 2}), "the lines on both sides of it");
    CHECK(left.errors.size() == 1
            && left.errors[0].contains(
              fmt::format("ended without writing {} bytes", missing.frame.size())),
          "and how much is missing");
    fs::remove_all(dir);
}

// Behind a hole the bytes begin inside a record, and a byte there that looks like a frame's start asks for bytes that
// never end it: the lines behind it come all the same, with what the hole cut said, and the boot goes on - its place is
// not between two boots, and keeps a record's head that the journal ends in.
void gapCutsARecord() {
    auto const dir = scratch("gapcut");
    for(bool const inOneBlock : {false, true}) {
        fs::remove_all(dir);
        fs::create_directories(dir);
        World world;
        world.begin();
        world.line(0);
        world.tell(0, 2);   // a record's head: its rest goes with the hole
        world.line(1);
        world.tell(1, 2);
        auto const in = world.blocks.size();
        world.tell(0, 100);
        world.line(0);
        world.tell(0, 100);
        auto const gone = world.blocks.size();
        // a frame's start, a known format and a string of 200 bytes to come
        world.strings.strings[static_cast<std::uint16_t>(999)] = "{}\x1es";
        for(auto const b : {std::byte{0x11},
                            remote_fmt::protocol::startMarker,
                            std::byte{999 & 0xFF},
                            std::byte{999 >> 8},
                            std::byte{200}})
        {
            world.waiting[0].push_back(b);
        }
        if(!inOneBlock) { world.tell(0, 5); }
        for(unsigned i = 0; i != 20; ++i) {
            world.line(0);
            world.tell(0, 4);
        }
        world.tell(0, 100);
        world.tell(1, 100);   // ring 1 lost nothing: its record goes on
        world.line(0);
        world.tell(0, 3);
        auto blocks = world.blocks;
        blocks.erase(blocks.begin() + static_cast<std::ptrdiff_t>(in),
                     blocks.begin() + static_cast<std::ptrdiff_t>(gone));
        auto const            left = replayOf(world, dir, blocks);
        std::vector<unsigned> all;
        for(unsigned i = 3; i != 23; ++i) { all.push_back(i); }
        CHECK(left.lines[0] == all, "every line behind the hole");
        CHECK(left.lines[1] == world.lines[1], "and the record of the ring that lost nothing");
        CHECK(left.errors.size() == 2
                && left.errors[0].contains("dropped 7 bytes of lines cut by a hole in the stream")
                && left.errors[1].contains("ended without writing"),
              "what the hole cut and what it took, each said once");
        CHECK(left.place && !left.place->between && left.place->carry.at(0).bytes.size() == 3,
              "the boot goes on: the head at the journal's end is kept for its rest");
    }
    fs::remove_all(dir);
}

// The journal ends behind a hole, inside the record the hole cut: the place says so, and what the next decoder of the
// ring gets first - that record's rest - is the hole's, not damage of the stream. The same where the blocks went by
// with nothing of them decoded.
void endsBehindAGap() {
    auto const dir = scratch("gapend");
    for(bool const withStrings : {true, false}) {
        fs::remove_all(dir);
        fs::create_directories(dir);
        World world;
        world.begin();
        world.line(0);
        world.tell(0, 100);
        auto const in = world.blocks.size();
        world.line(0);
        world.tell(0, 1);   // the hole
        world.tell(0, 1);   // of that record's middle: all the journal has behind it
        auto const end = world.blocks.size();
        world.line(0);
        world.tell(0, 100);   // its rest, and a whole one
        auto blocks = world.blocks;
        blocks.resize(end);
        blocks.erase(blocks.begin() + static_cast<std::ptrdiff_t>(in));
        auto const left = replayOf(world, dir, blocks, withStrings);
        CHECK(left.lines[0].size() == (withStrings ? 1U : 0U), "the line in front of the hole");
        CHECK(left.place && left.place->carry.at(0).behindHole, "the place stands behind a hole");
        if(!left.place) { continue; }

        std::vector<std::string>         lines;
        std::vector<std::string>         errors;
        uc_log::printer::KilledLog const log{
          .entry    = [&](std::size_t, std::string_view m, auto const&) { lines.emplace_back(m); },
          .writeAll = [] { return std::optional{WrittenLog{}}; },
          .strings  = [](fs::path const&) { return std::optional<uc_log::printer::LogStrings>{}; },
          .wrong    = [&](std::string_view m, auto) { errors.emplace_back(m); },
          .say      = [](std::string_view) {},
          .sayError = [](std::string_view) {}};
        Replay next{*left.place, {}, world.strings, log};
        for(std::size_t i = end; i != world.blocks.size(); ++i) {
            CHECK(next.take(world.blocks[i]) == Replay::Taken::yes, "what comes behind it");
        }
        CHECK(lines.size() == 1, "the whole line there");
        CHECK(errors.size() == 1 && errors[0].contains("of lines cut by a hole in the stream"),
              "the cut record's rest: the hole's");
        CHECK(!next.place().carry.at(0).behindHole, "and the hole is behind it");
    }
    fs::remove_all(dir);
}

// A printer killed before its place moved leaves the hole it said to the next one: not said again, and a later hole is.
void gapSaidOnce() {
    auto const dir = scratch("gaponce");
    World      world;
    world.begin();
    for(unsigned i = 0; i != 6; ++i) {
        world.line(0);
        world.tell(0, 4);
    }
    auto blocks = world.blocks;
    blocks.erase(blocks.begin() + 2);
    auto const first = replayOf(world, dir, {blocks.begin(), blocks.begin() + 3});
    CHECK(first.errors.size() == 1 && first.place && first.place->hole, "said");
    CHECK(first.writtenAt == std::vector<std::size_t>({0, 0, 2, 2}),
          "and written, in front of the place that says so");
    auto const again = replayLeft(world, dir);
    CHECK(again.errors.empty() && again.lines[0] == std::vector<unsigned>({0, 2}),
          "the next printer has the lines, and no second loss");
    {
        // and it goes on from the place: the source finds the same hole between the place and the probe's first block
        PlaceKeeper keeper{dir / "probe_place", std::string{target}};
        auto const  kept = keeper.takeFile();
        auto const  from = world.blocks[2].position;
        auto const  to   = world.blocks[3].position;
        CHECK(kept && *kept && keeper.unsaid(from, to) == 0 && keeper.unsaid(from, to + 7) == 7,
              "known to whoever reads the place: of a longer one the rest is to be said");
        if(!kept || !*kept) { return; }
        keeper.begin(**kept, WrittenLog{});
        CHECK(keeper.unsaid(from, to) == 0, "in the stream that goes on");
        auto other  = **kept;
        other.token = 78;
        keeper.begin(other, WrittenLog{});
        CHECK(keeper.unsaid(from, to) == to - from, "another stream's positions are its own");
    }
    fs::remove_all(dir);
}

// What the probe had to say in the stream is said by the printer that writes the log.
void lostAtTheProbe() {
    auto const dir = scratch("lost");
    World      world;
    world.begin();
    world.line(0);
    world.tell(0, 2);
    world.add(W::RttEvent{.what = RttChange::lost, .ring = 0, .bytes = 5});
    auto const left = replayOf(world, dir, world.blocks);
    CHECK(left.errors.size() == 1
            && left.errors[0].contains("5 bytes of the log lost at the probe"),
          "bytes lost at the probe");
    CHECK(left.lines[0].empty() && left.place && left.place->carry.at(0).bytes.size() == 2
            && left.place->handed.at(0) == 2 && left.place->more.at(0) == 1,
          "a record that is not whole: its head for the decoder, its tail to come");
    fs::remove_all(dir);
    fs::create_directories(dir);
    CHECK(replayOf(world, dir, world.blocks, true, world.blocks.back().position).errors.empty(),
          "the killed printer had said it: not again");
    fs::remove_all(dir);
}

// A boot in the stream: the lines of the one before are written before the next one's come (its times start again).
void bootBetween() {
    auto const dir = scratch("boot");
    World      world;
    world.begin();
    world.line(0);
    world.line(1);
    world.tell(0, 100);
    world.tell(1, 100);
    world.line(0);
    world.tell(0, 2);
    world.boot();
    world.line(0);
    world.tell(0, 100);
    auto const left = replayOf(world, dir, world.blocks);
    CHECK(left.lines == world.lines && left.errors.empty(), "the lines of both");
    CHECK(left.writtenAt == std::vector<std::size_t>({0, 0, 2, 3}),
          "all written: at the start, at each boot, at the end");
    CHECK(left.place && left.place->session == world.session && left.place->epoch == world.epoch
            && !left.place->between,
          "the place in the new boot");
    fs::remove_all(dir);
    fs::create_directories(dir);
    auto const ended = replayOf(world, dir, {world.blocks.begin(), world.blocks.end() - 2});
    CHECK(ended.place && ended.place->between
            && ended.place->more == std::vector<std::uint8_t>(rings),
          "behind a run that ended: nothing of it to come");
    fs::remove_all(dir);
    fs::create_directories(dir);
    auto const begun = replayOf(world, dir, {world.blocks.begin(), world.blocks.end() - 1});
    CHECK(begun.place && !begun.place->between && begun.place->session == world.session
            && begun.place->epoch == world.epoch,
          "behind a beginning, the last there is: in that boot");
    fs::remove_all(dir);
}

// Another image's boot in the journal - and one whose image is not known: the boots of the place's image are written
// with its strings, the rest is the source's, which knows the image that runs.
void flashedBetween() {
    auto const dir = scratch("flashed");
    for(bool const known : {true, false}) {
        fs::remove_all(dir);
        fs::create_directories(dir);
        World world;
        world.begin();
        world.line(0);
        world.tell(0, 100);
        world.boot();
        world.line(1);
        world.tell(1, 100);
        auto const old    = world.lines;
        auto const before = world.blocks.size() + 1;   // (the replaced image's end)
        // an image without a build id leaves what an earlier boot wrote: the same words, read at another epoch
        world.build = known ? 0x99U : world.build ^ 0x0000'0002'0000'0002U ^ 0x0000'0006'0000'0006U;
        world.boot();
        world.line(0);
        world.tell(0, 100);
        auto const left = replayOf(world, dir, world.blocks);
        CHECK(left.lines == old && left.errors.empty(), "the replaced image's lines, no other");
        CHECK(left.place && left.place->between
                && left.place->had == world.blocks[before - 1].position,
              "the place in front of the other's boot");
        CHECK(left.rest.size() == world.blocks.size() - before
                && left.rest.front().position == world.blocks[before].position
                && left.rest.back().frame == world.blocks.back().frame,
              "every block from its beginning on is left to the source");
    }
    fs::remove_all(dir);
}

// The same boot again - the probe's session ended with its last client and began anew - is no other image's, also where
// nothing is known of its image.
void sameBootAgain() {
    auto const dir = scratch("again");
    World      world;
    world.begin();
    world.line(0);
    world.tell(0, 100);
    KeptPlace const place{
      .serial   = 1,
      .run      = 1,
      .token    = 77,
      .next     = 0,
      .epoch    = 2,
      .fenced   = true,
      .handed   = {0, 0},
      .more     = {0, 0},
      .logRings = {0, 1}
    };
    std::vector<std::string>         lines;
    uc_log::printer::KilledLog const log{
      .entry    = [&](std::size_t, std::string_view m, auto const&) { lines.emplace_back(m); },
      .writeAll = [] { return std::optional{WrittenLog{}}; },
      .strings  = [](fs::path const&) { return std::optional<uc_log::printer::LogStrings>{}; },
      .wrong    = [](std::string_view, auto) {},
      .say      = [](std::string_view) {},
      .sayError = [](std::string_view) {}};
    Replay replay{place, {}, world.strings, log};
    for(auto const& block : world.blocks) {
        CHECK(replay.take(block) == Replay::Taken::yes, "every block of it");
    }
    CHECK(lines.size() == 1, "and its line");
    world.boot();
    CHECK(replay.take(world.blocks.back()) == Replay::Taken::otherBoot, "the next boot's is");
    fs::remove_all(dir);
}

// A boot among the blocks the journal could not take: the rings' offsets start lower behind it.
void bootInTheGap() {
    auto const dir = scratch("bootgap");
    World      world;
    world.begin();
    for(unsigned i = 0; i != 3; ++i) { world.line(0); }
    world.tell(0, 100);
    world.boot();
    auto const in = world.blocks.size();
    world.line(0);
    world.tell(0, 100);
    auto blocks = world.blocks;
    blocks.erase(blocks.begin() + 2, blocks.begin() + static_cast<std::ptrdiff_t>(in));
    auto const left = replayOf(world, dir, blocks);
    CHECK(
      left.lines[0] == std::vector<unsigned>({0, 1, 2}),
      "of the boot behind it no line: its beginning, which names its image, went with the hole");
    CHECK(left.errors.size() == 2 && left.errors[0].contains("ended without writing")
            && left.errors[1].contains("4 bytes of the log are of a boot whose"),
          "both said");
    CHECK(left.place && left.place->between && left.place->handed[0] == 4
            && left.place->carry[0].nothing(),
          "the place between two boots, behind what was left out");
    fs::remove_all(dir);
}

// The same with another image's boot, whose strings stand at the same ids: not one line of it is made with the place's
// strings - where the hole began inside the place's boot, where it began between two boots, and where a record of the
// place's boot was cut -, what is left out is said once, and a boot whose beginning is there is read again.
void anotherImageInTheGap() {
    auto const dir = scratch("otherimagegap");
    for(std::size_t const keep : {2U, 3U, 4U}) {   // blocks in front of the hole
        fs::remove_all(dir);
        fs::create_directories(dir);
        World world;
        world.begin();
        for(unsigned i = 0; i != 3; ++i) { world.line(0); }
        world.tell(0, 12);
        world.line(0);
        world.tell(0, 2);   // a record's head
        world.build = 0x99;
        world.boot();
        auto const in = world.blocks.size();
        world.line(0);
        world.line(1);
        world.tell(0, 100);
        world.tell(1, 100);
        auto const behind = world.blocks.size();
        world.build       = World::firstBuild;
        world.boot();
        world.line(0);
        world.tell(0, 100);
        auto const cut = [&](std::size_t size) {
            std::vector<JournalBlock> blocks{world.blocks.begin(),
                                             world.blocks.begin()
                                               + static_cast<std::ptrdiff_t>(size)};
            blocks.erase(blocks.begin() + static_cast<std::ptrdiff_t>(keep),
                         blocks.begin() + static_cast<std::ptrdiff_t>(in));
            return blocks;
        };
        auto const left = replayOf(world, dir, cut(behind));
        CHECK(left.lines[0] == std::vector<unsigned>({0, 1, 2}) && left.lines[1].empty(),
              "no line of the other image's boot");
        CHECK(left.errors.size() == 2
                && left.errors[1].contains("8 bytes of the log are of a boot whose"),
              "said");
        CHECK(left.place && left.place->between && left.place->carry[0].nothing(),
              "no head of a record goes on behind it");
        auto const again = replayLeft(world, dir);
        CHECK(again.errors.empty(), "once, by however many printers");
        fs::remove_all(dir);
        fs::create_directories(dir);
        auto const on = replayOf(world, dir, cut(world.blocks.size()));
        CHECK(on.lines[0].size() == 4 && on.lines[0].back() == world.lines[0].back()
                && on.lines[1].empty(),
              "the boot of the place's image behind it: read");
        CHECK(on.errors.size() == 2 && on.place && !on.place->between
                && on.place->epoch == world.epoch,
              "the place in it");
        // a second hole behind that boot's beginning: said with the first, and not again either
        for(unsigned i = 0; i != 2; ++i) {
            world.line(0);
            world.tell(0, 100);
        }
        auto both = cut(world.blocks.size());
        both.erase(both.end() - 2);
        fs::remove_all(dir);
        fs::create_directories(dir);
        CHECK(replayOf(world, dir, both).errors.size() == 2
                && replayLeft(world, dir).errors.empty(),
              "both holes, once");
    }
    fs::remove_all(dir);
}

// More of a boot nothing is known of, received by a printer that has said the hole in front of it, and is killed too:
// left out and said, once.
void moreOfTheUnknownBoot() {
    auto const dir = scratch("moreunknown");
    World      world;
    world.begin();
    world.line(0);
    world.tell(0, 100);
    world.boot();
    auto const in = world.blocks.size();
    world.line(0);
    world.tell(0, 100);
    auto const known = world.blocks.size();
    world.line(0);
    world.tell(0, 100);
    CHECK(replayOf(world, dir, {world.blocks[0], world.blocks[1], world.blocks[in]}).errors.size()
            == 2,
          "the hole, and what is left out");
    {
        PlaceKeeper keeper{dir / "probe_place", std::string{target}};
        auto const  kept = keeper.takeFile();
        CHECK(kept && *kept, "the place behind it");
        if(!kept || !*kept) { return; }
        keeper.begin(**kept, WrittenLog{});
        keeper.received(world.blocks[known].position, world.blocks[known].frame);
        keeper.journal();
    }
    auto const more = replayLeft(world, dir);
    CHECK(more.lines[0].empty() && more.errors.size() == 1
            && more.errors[0].contains("4 bytes of the log are of a boot whose"),
          "the rest of it");
    CHECK(replayLeft(world, dir).errors.empty(), "once");
    fs::remove_all(dir);
}

// A boot whose beginning is missing with no hole to see in the stream's positions, and bytes behind a hole in a boot of
// an image without the RTT epoch: neither is known to be the place's boot.
void unknownWithoutAnEpoch() {
    World world;
    world.line(0);
    world.tell(0, 100);
    for(bool const fenced : {true, false}) {
        KeptPlace const place{
          .serial   = 1,
          .run      = 1,
          .token    = 77,
          .next     = 0,
          .epoch    = fenced ? 4U : 0U,
          .fenced   = fenced,
          .handed   = {0, 0},
          .more     = {0, 0},
          .logRings = {0, 1}
        };
        std::size_t                      lines{};
        uc_log::printer::KilledLog const log{
          .entry    = [&](std::size_t, std::string_view, auto const&) { ++lines; },
          .writeAll = [] { return std::optional{WrittenLog{}}; },
          .strings  = [](fs::path const&) { return std::optional<uc_log::printer::LogStrings>{}; },
          .wrong    = [](std::string_view, auto) {},
          .say      = [](std::string_view) {},
          .sayError = [](std::string_view) {}};
        Replay replay{place, {}, world.strings, log};
        auto   block = world.blocks.front();
        if(!fenced) { block.position += 100; }   // (behind a hole)
        CHECK(replay.take(block) == Replay::Taken::yes && lines == 0, "no line of it");
        CHECK(replay.leftOut().size() == 1 && replay.holes().size() == (fenced ? 0U : 1U)
                && replay.place().between,
              "left out, the place between two boots");
    }
}

// Two holes: what both took is said.
void twoGaps() {
    auto const dir = scratch("twogaps");
    World      world;
    world.begin();
    for(unsigned i = 0; i != 6; ++i) {
        world.line(0);
        world.tell(0, 4);
    }
    auto       blocks  = world.blocks;
    auto const missing = blocks[2].frame.size() + blocks[4].frame.size();
    blocks.erase(blocks.begin() + 4);
    blocks.erase(blocks.begin() + 2);
    auto const left = replayOf(world, dir, blocks);
    CHECK(left.lines[0] == std::vector<unsigned>({0, 2, 4, 5}), "every line that is there");
    CHECK(left.errors.size() == 1
            && left.errors[0].contains(fmt::format("ended without writing {} bytes", missing)),
          "the bytes of both");
    fs::remove_all(dir);
}

// Bytes of a ring that come twice, and a record whose tail comes late: each line once, none given up.
void bytesAgain() {
    auto const dir = scratch("bytes");
    World      world;
    world.begin();
    world.line(0);
    world.line(0);
    world.line(1);
    auto const ring = world.waiting[0];
    world.tell(0, 6);
    world.tell(1, 100);   // (its line takes the log 20 s)
    world.add(W::RttData{
      .ring   = 0,
      .epoch  = world.epoch,
      .offset = 3,
      .data   = {ring.begin() + 3, ring.end()},
      .more   = false
    });
    auto const left = replayOf(world, dir, world.blocks);
    CHECK(left.lines == world.lines && left.errors.empty(), "every line once");
    CHECK(left.place && left.place->handed.at(0) == ring.size()
            && left.place->carry.at(0).nothing(),
          "and nothing left over");
    fs::remove_all(dir);
}

// The boots the replay read, for the count of those nobody did: each told once, with its first bytes and the boot read
// before it - none without a line, none again for a session that goes on in the same boot -, and the place knows the
// last one.
void bootsRead() {
    World world;
    world.begin();
    world.line(0);
    world.tell(0, 100);
    world.begin();   // the same boot
    world.line(0);
    world.tell(0, 100);
    world.boot();      // nothing read of it
    ++world.session;   // one nobody saw
    world.epoch += 2;
    world.boot();
    auto const last = world.words(world.session);
    for(int i = 0; i != 2; ++i) {
        world.line(0);
        world.tell(0, 100);
    }
    using uc_log::probe::ReadBoot;

    struct Told {
        ReadBoot                      before{};
        std::uint32_t                 epoch{};
        uc_log::printer::SessionBoots boots{};
    };

    ReadBoot const first{.epoch = 2, .logged = 0x0001'0002};
    for(bool const decodes : {true, false}) {
        for(bool const known : {true, false}) {
            std::vector<Told>                told;
            uc_log::printer::KilledLog const log{
              .entry    = [](std::size_t, std::string_view, auto const&) {},
              .writeAll = [] { return std::optional{WrittenLog{}}; },
              .strings
              = [](fs::path const&) { return std::optional<uc_log::printer::LogStrings>{}; },
              .wrong = [](std::string_view, auto) {},
              .bootRead =
                [&](ReadBoot const& before, std::uint32_t epoch, auto const& boots) {
                    told.push_back({.before = before, .epoch = epoch, .boots = boots});
                },
              .say      = [](std::string_view) {},
              .sayError = [](std::string_view) {}};
            KeptPlace const place{
              .serial   = 1,
              .run      = 1,
              .token    = 77,
              .next     = 0,
              .between  = true,
              .read     = known ? std::optional{first}
                      : std::nullopt,
              .handed   = {0, 0},
              .more     = {0, 0},
              .image    = BootImage{.epoch = 2, .build = World::firstBuild},
              .logRings = {0, 1}
            };
            Replay replay{place, {}, decodes ? std::optional{world.strings} : std::nullopt, log};
            for(auto const& block : world.blocks) { static_cast<void>(replay.take(block)); }
            ReadBoot const newest{.epoch = world.epoch, .logged = last.logged};
            if(decodes) {
                CHECK(told.size() == 1 && told[0].before == first && told[0].epoch == world.epoch
                        && told[0].boots.logged == last.logged && told[0].boots.check == last.check,
                      "the boot behind the two, once");
                CHECK(replay.place().read == std::optional{newest}, "the last one read");
            } else {
                CHECK(told.empty() && replay.place().read == place.read, "no line: none read");
            }
        }
    }
}

// The boots passed unread stand in the killed printer's log above the first line of the boot behind them: not told again
// where that line is there already. And a boot only the beginning of a record came of is not read: the next one tells.
void bootsToldOnce() {
    using uc_log::probe::ReadBoot;
    for(std::size_t const there : {0U, 1U, 2U, 3U}) {   // lines of the log file behind the place
        World world;
        world.begin();
        world.line(0);
        world.tell(0, 100);
        ++world.session;   // one nobody saw
        world.epoch += 2;
        world.boot();
        for(int i = 0; i != 2; ++i) {
            world.line(0);
            world.tell(0, 100);
        }
        std::size_t                      told{};
        uc_log::printer::KilledLog const log{
          .entry    = [](std::size_t, std::string_view, auto const&) {},
          .writeAll = [] { return std::optional{WrittenLog{}}; },
          .strings  = [](fs::path const&) { return std::optional<uc_log::printer::LogStrings>{}; },
          .wrong    = [](std::string_view, auto) {},
          .bootRead = [&](auto const&, std::uint32_t, auto const&) { ++told; },
          .say      = [](std::string_view) {},
          .sayError = [](std::string_view) {}};
        KeptPlace const place{
          .serial   = 1,
          .run      = 1,
          .token    = 77,
          .next     = 0,
          .between  = true,
          .handed   = {         0,                          0},
          .more     = {         0,                          0},
          .image    = BootImage{.epoch = 2, .build = World::firstBuild},
          .logRings = {         0,                          1}
        };
        Replay replay{place,
                      there == 0 ? uc_log::printer::LineCounts{}
                                 : uc_log::printer::LineCounts{{0, there}},
                      std::optional{world.strings},
                      log};
        for(auto const& block : world.blocks) { static_cast<void>(replay.take(block)); }
        CHECK(told == (there < 2 ? 1U : 0U), "told where the boot's first line is not in the log");
        CHECK(replay.place().read.value_or(ReadBoot{}).epoch == world.epoch, "read either way");
    }
    {
        World world;
        world.begin();
        world.line(0);
        world.tell(0, 100);
        auto const first = world.epoch;
        world.boot();
        world.line(0);
        world.tell(0, 3);   // the beginning of its first record
        std::size_t                      told{};
        uc_log::printer::KilledLog const log{
          .entry    = [](std::size_t, std::string_view, auto const&) {},
          .writeAll = [] { return std::optional{WrittenLog{}}; },
          .strings  = [](fs::path const&) { return std::optional<uc_log::printer::LogStrings>{}; },
          .wrong    = [](std::string_view, auto) {},
          .bootRead = [&](auto const&, std::uint32_t, auto const&) { ++told; },
          .say      = [](std::string_view) {},
          .sayError = [](std::string_view) {}};
        KeptPlace const place{
          .serial   = 1,
          .run      = 1,
          .token    = 77,
          .next     = 0,
          .between  = true,
          .handed   = {         0,                          0},
          .more     = {         0,                          0},
          .image    = BootImage{.epoch = 2, .build = World::firstBuild},
          .logRings = {         0,                          1}
        };
        Replay replay{place, {}, std::optional{world.strings}, log};
        for(auto const& block : world.blocks) { static_cast<void>(replay.take(block)); }
        CHECK(told == 0 && replay.place().read.value_or(ReadBoot{}).epoch == first,
              "no line of the second boot yet");
    }
}

// ---- the keeper

void oneAtATime() {
    auto const dir = scratch("lock");
    KeptPlace  place{.serial = 1, .run = 1, .token = 5, .handed = {0}, .more = {0}};
    {
        PlaceKeeper first{dir / "probe_place", std::string{target}};
        CHECK(!first.takeFile(), "no place yet");
        first.begin(place, WrittenLog{});
        auto const  before = textOf(dir / "probe_place");
        PlaceKeeper second{dir / "probe_place", std::string{target}};
        CHECK(!second.takeFile(), "a second printer gets none");
        auto const said = second.takeTrouble();
        CHECK(said && said->contains("another printer keeps its place"), "said why");
        ++place.token;
        second.begin(place, WrittenLog{});
        second.received(0, bytes(5, 0));
        second.journal();
        CHECK(textOf(dir / "probe_place") == before && journals(dir).empty(),
              "and leaves the first one's alone");
    }
    PlaceKeeper third{dir / "probe_place", std::string{target}};
    CHECK(third.takeFile().has_value(), "the first one gone: the place is there for the next");
    fs::remove_all(dir);
}

// Beside the place while its log file goes on: the catalog in use and no other, a journal no longer than what the place
// does not cover - and said, where it could not take a block.
void keptBeside() {
    auto const dir    = scratch("beside");
    auto const others = [&] {
        std::size_t n{};
        for(auto const& e : fs::directory_iterator{dir}) {
            n += e.path().filename().string().contains(".strings.") ? 1U : 0U;
        }
        return n;
    };
    PlaceKeeper keeper{dir / "probe_place", std::string{target}, 600, 2'000};
    static_cast<void>(keeper.takeFile());
    KeptPlace        place{.serial = 1, .run = 1, .token = 5, .handed = {0}, .more = {0}};
    WrittenLog const log{.file = dir / "a.rttlog", .size = 0, .ahead = {}};
    place.strings = keeper.keepStrings("the first");
    keeper.begin(place, std::nullopt);   // no log file yet: no place, and no journal behind it
    keeper.received(0, bytes(100, 0));
    keeper.journal();
    CHECK(journals(dir).empty() && !keeper.takeTrouble(), "nothing kept, nothing to say");
    keeper.begin(place, log);
    place.strings = keeper.keepStrings("the second");
    CHECK(others() == 2, "both, until the place names the second");
    keeper.begin(place, log);
    CHECK(others() == 1 && keeper.strings(place), "then that one alone");
    bool few{true};
    for(std::uint64_t i = 0; i != 50; ++i) {
        keeper.received(i * 100, bytes(100, 0));
        keeper.journal();
        place.had = i * 100;
        keeper.written(keeper.snapshot(place), {}, log);
        few = few && journals(dir).size() <= 2;
    }
    CHECK(few && !keeper.takeTrouble(), "a journal of one or two files, however much came");
    for(std::uint64_t i = 50; i != 100; ++i) {
        keeper.received(i * 100, bytes(100, 0));
        keeper.journal();
    }
    auto const said = keeper.takeTrouble();
    CHECK(said && said->contains("no more are kept") && !keeper.takeTrouble(),
          "the log file not written: said when the journal is full, once");
    fs::remove_all(dir);
}

void movedDirectory() {
    auto const dir   = scratch("from");
    auto const to    = scratch("to");
    auto const world = World::make(3, 10, 0);
    {
        PlaceKeeper keeper{dir / "probe_place", std::string{target}};
        static_cast<void>(keeper.takeFile());
        KeptPlace place{
          .serial   = 1,
          .run      = 1,
          .token    = 77,
          .between  = true,
          .handed   = {         0,                          0},
          .more     = {         0,                          0},
          .strings  = keeper.keepStrings(world.catalog),
          .image    = BootImage{.epoch = 2, .build = World::firstBuild},
          .logRings = {         0,                          1}
        };
        keeper.begin(place, WrittenLog{});
        keeper.received(world.blocks[0].position, world.blocks[0].frame);
        keeper.received(world.blocks[1].position, world.blocks[1].frame);
        keeper.journal();
        place.had = world.blocks[0].position;
        keeper.written(keeper.snapshot(place),
                       {},
                       {.file = to / "a.rttlog", .size = 0, .ahead = {}});
        keeper.received(world.blocks[2].position, world.blocks[2].frame);
        keeper.journal();
        CHECK(!keeper.takeTrouble(), "nothing to say");
        CHECK(!fs::exists(dir / "probe_place") && journals(dir).empty(), "gone from the old one");
    }
    PlaceKeeper next{to / "probe_place", std::string{target}};
    auto const  killed = next.recover(WrittenLog{});
    CHECK(killed && killed->blocks.size() == 2 && killed->strings
            && textOf(*killed->strings) == world.catalog,
          "the blocks behind the place, those of before the move too, and their catalog");
    fs::remove_all(dir);
    // a directory another printer keeps its place in: the place stays, and names its log file
    auto const  own = scratch("own");
    PlaceKeeper keeper{own / "probe_place", std::string{target}};
    static_cast<void>(keeper.takeFile());
    KeptPlace place{.serial = 1, .run = 1, .token = 78, .handed = {0}, .more = {0}};
    keeper.begin(place, WrittenLog{});
    auto const theirs = textOf(to / "probe_place");
    for(std::uint64_t i = 0; i != 3; ++i) {
        place.had = i;
        keeper.written(keeper.snapshot(place),
                       {},
                       {.file = to / "b.rttlog", .size = 9, .ahead = {}});
    }
    auto const kept = placeFile::parse(textOf(own / "probe_place"));
    CHECK(kept && kept->had == std::optional<std::uint64_t>{2} && kept->log.file == to / "b.rttlog"
            && textOf(to / "probe_place") == theirs,
          "it stays where it was");
    auto const said = keeper.takeTrouble();
    CHECK(said && said->contains("another printer's") && !keeper.takeTrouble(), "said once");
    fs::remove_all(own);
    fs::remove_all(to);
}

void forgotten() {
    auto const dir = scratch("forgotten");
    KeptPlace  place{.serial = 1, .run = 1, .token = 5, .handed = {0}, .more = {0}};
    {
        PlaceKeeper keeper{dir / "probe_place", std::string{target}};
        static_cast<void>(keeper.takeFile());
        keeper.begin(place, WrittenLog{});
        keeper.received(0, bytes(5, 0));
        keeper.journal();
        auto const old = keeper.snapshot(place);
        keeper.forget();
        CHECK(!fs::exists(dir / "probe_place") && journals(dir).empty(),
              "place and journal are gone");
        keeper.written(old, {}, WrittenLog{});
        CHECK(!fs::exists(dir / "probe_place"), "a snapshot taken before does not bring it back");
        ++place.token;
        keeper.begin(place, WrittenLog{});
        keeper.received(0, bytes(5, 0));
        keeper.journal();
    }
    PlaceKeeper next{dir / "probe_place", std::string{target}};
    auto const  killed = next.recover(WrittenLog{});
    CHECK(killed && killed->place.token == 6 && killed->blocks.size() == 1,
          "the next place is kept from its beginning");
    fs::remove_all(dir);
}
}   // namespace

int main(int    argc,
         char** argv) {
    uc_log::printer::VirtualTime const time;
    return uc_log::test::run(argc,
                             argv,
                             {
                               {             "tornTail",              tornTail},
                               {           "blocksKept",            blocksKept},
                               {           "begunAgain",            begunAgain},
                               {               "copied",                copied},
                               {         "logFilesTail",          logFilesTail},
                               {             "segments",              segments},
                               {                "limit",                 limit},
                               {           "writeError",            writeError},
                               {       "killedAnywhere",        killedAnywhere},
                               {       "ofAnotherImage",        ofAnotherImage},
                               {       "flashedBetween",        flashedBetween},
                               {        "sameBootAgain",         sameBootAgain},
                               {                  "gap",                   gap},
                               {       "gapCutsARecord",        gapCutsARecord},
                               {       "endsBehindAGap",        endsBehindAGap},
                               {          "gapSaidOnce",           gapSaidOnce},
                               {       "lostAtTheProbe",        lostAtTheProbe},
                               {          "bootBetween",           bootBetween},
                               {         "bootInTheGap",          bootInTheGap},
                               { "anotherImageInTheGap",  anotherImageInTheGap},
                               {              "twoGaps",               twoGaps},
                               { "moreOfTheUnknownBoot",  moreOfTheUnknownBoot},
                               {"unknownWithoutAnEpoch", unknownWithoutAnEpoch},
                               {           "bytesAgain",            bytesAgain},
                               {            "bootsRead",             bootsRead},
                               {        "bootsToldOnce",         bootsToldOnce},
                               {           "oneAtATime",            oneAtATime},
                               {           "keptBeside",            keptBeside},
                               {       "movedDirectory",        movedDirectory},
                               {            "forgotten",             forgotten},
    });
}
