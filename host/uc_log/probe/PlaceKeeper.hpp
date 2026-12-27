#pragma once
// A printer's place in a probe's RTT stream (uc_log/probe/ProbeRtt.hpp) as far as its log file has it, kept so that
// a printer started after one that ended goes on where that one stopped - with every line once, also behind one that was
// KILLED (SIGKILL, a crash, the OOM killer).
//
// The printer tells the probe (StreamAck) what it has RECEIVED - taken from the stream into its own memory -, not what
// is in its log file: a log file written late must not hold the probe's stream ring, and with it the pump and the
// target's rings (a small ring loses records then). So the probe keeps nothing of what the printer has, and the printer
// keeps it itself, in its log directory:
//   - the place (this file's KeptPlace): how far the log file has the stream. snapshot() takes it as it stands now, with
//     every block handed to the decoder until then; written() puts it into the file once everything made of those bytes
//     is in the log file - with the bytes of each up ring the decoder still holds unfinished (the head of a record whose
//     tail comes behind them) and where the log file stood then;
//   - the journal (Journal.hpp): the blocks received behind the place, each written before the probe is told of it and
//     before the decoder gets it;
//   - the string catalog those blocks are decoded with (`<place>.strings.<hash>`): the build may have been replaced by
//     the time the next printer starts.
//
// What the next printer does with it (recover(), Replay.hpp): it decodes the journal's blocks behind the place with
// that catalog, leaves out the lines that are in the log file already, and goes on behind the last block. Which lines
// those are: the merge of the channels by target time goes on across the snapshots' fences (TimeDelayedQueue rule 5),
// so rows of lines behind the place are in the file - but of each channel always its first ones, so a count per channel
// says it (printer/WrittenLog.hpp): the ones written in front of the place's point in the file (`ahead`), and the rows
// behind it. A printer killed while it does that leaves the same: it keeps the place with its own log file and the
// lines counted so far before it writes one.
//
// The place's file is replaced whole (written beside it, then renamed over it), in the directory of the log file (a log
// directory changed at run time takes place, journal and catalog along): a printer killed at any moment leaves the old
// place or the new one, never part of one. It is read once; what is not this format exactly - another program's file, a
// cut one, one of another probe or target (the caller compares) - is no place, said and replaced by the next one
// written. One printer at a time keeps a place in a directory: it holds a lock on `<place>.lock`, which the kernel
// takes back however it ends; a second one keeps none.
//
// What a printer that ENDS (a stop, SIGINT, SIGTERM, a closed window) leaves: every line of what it received in the
// log file - its session's end drains the stream, decodes it and writes the log in front of the last place -, the
// unfinished heads in the place, and no journal.
//
// Not covered, and said where it happens: blocks the journal could not take (a full disk, Journal::defaultTotal): the
// next printer finds its first block behind the last one the journal has and says how many bytes of the stream went with
// the printer before (ProbeRtt). Not covered: a machine that loses power (nothing is synced to the disk); a damaged
// record the killed printer had given up on (RttChannel's timeout) and lines behind it in the same 200 ms, which the
// next one gives up on in its own time.
#include "uc_log/detail/Lifetimebound.hpp"
#include "uc_log/detail/RttEpoch.hpp"
#include "uc_log/printer/BootLedger.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/RttlogTail.hpp"
#include "uc_log/printer/Unfinished.hpp"
#include "uc_log/printer/WrittenLog.hpp"
#include "uc_log/probe/Journal.hpp"
#include "uc_log/probe/Wire.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <expected>
#include <fcntl.h>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <ios>
#include <iterator>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace uc_log::probe {

/// Which image a boot ran, by the build id in its boot words (Wire.hpp BootWords), and that boot's epoch.
struct BootImage {
    std::uint32_t epoch{};
    std::uint64_t build{};
    bool          operator==(BootImage const&) const = default;

    /// nullopt: a session without the words. At an odd epoch the boot was not through its start-up and had left no words
    /// yet (detail/RttEpoch.hpp: a flashing halted it there): they are the boot's before, and XOR that one's epoch.
    static std::optional<BootImage> of(std::optional<BootWords> const& boots,
                                       std::uint32_t                   epoch) {
        if(!boots) { return std::nullopt; }
        auto const odd = epoch & 1U;
        return BootImage{.epoch = epoch - odd,
                         .build = boots->build ^ ((std::uint64_t{odd} << 32U) | odd)};
    }
};

/// Whether two boots ran the same image; nullopt: not known - one without the words, or the same words read at two
/// epochs: none of the two boots wrote them (an image without a build id).
inline std::optional<bool> sameImage(std::optional<BootImage> const& a,
                                     std::optional<BootImage> const& b) {
    if(!a || !b) { return std::nullopt; }
    if(a->build == b->build) { return true; }
    auto const asRead = [](BootImage const& image) {
        return image.build ^ ((std::uint64_t{image.epoch} << 32U) | image.epoch);
    };
    if(asRead(*a) == asRead(*b)) { return std::nullopt; }
    return false;
}

/// The last boot whose lines are in the log: what the next printer counts the boots from that passed while none was there.
using ReadBoot = uc_log::printer::BootLedger::ReadBoot;

/// A log that begins in the boot of epoch `epoch` with none of its lines yet: the boots before it are not the log's.
inline std::optional<ReadBoot> nothingReadYet(std::optional<BootWords> const& boots,
                                              std::uint32_t                   epoch) {
    if(!boots) { return std::nullopt; }
    return ReadBoot{.epoch  = epoch,
                    .logged = uc_log::Detail::keptLogged(boots->logged, boots->check).value_or(0)};
}

/// What a file keeps of a printer's place: whose place it is, and where it stands (as PumpResume has it).
struct KeptPlace {
    std::uint32_t serial{};   // the probe's (Welcome::serial)
    std::uint32_t run{};      // the run of the probe the token is of (Welcome::run)
    std::uint32_t block{};    // the control block it reads
    std::string   target{};   // the printer's name of the target (--device), on one line
    std::uint64_t token{};
    std::optional<std::uint64_t>
      had{};   // the last block of the pump in the log, and every one in front of it
    std::optional<std::uint64_t> next{};   // where the block behind `had` begins in the stream
    std::optional<std::uint64_t> said{};   // the last block whose message was said
    /// Where the last hole ends whose loss was said: the block behind bytes that a killed printer had and its journal
    /// does not (PlaceKeeper::saidHole).
    std::optional<std::uint64_t> hole{};
    std::uint32_t                session{};
    std::uint32_t                epoch{};
    bool                         fenced{};
    bool                         between{};
    std::optional<BootWords>     boots{};   // the session's as it began (RttSession::boots)
    std::optional<ReadBoot>      read{};    // nullopt: the image has no such words
    std::vector<std::uint32_t>
      handed{};   // by up ring: the offset behind the last byte handed to the decoder
    /// By up ring: the last block handed out whole said more of the ring is to come (a record's tail).
    std::vector<std::uint8_t> more{};
    /// By up ring: of those bytes, the ones the decoder held unfinished (a record's head) - in the place, not the log -,
    /// and whether it stood behind a hole.
    std::vector<uc_log::printer::Unfinished> carry{};
    /// The catalog what stands behind the place is decoded with (PlaceKeeper::keepStrings); nullopt: not known.
    std::optional<std::uint64_t> strings{};
    /// A boot of the image that catalog is of; nullopt: not known.
    std::optional<BootImage> image{};
    /// What the session was opened with (RttOpen): the buffers of the block, the image's epoch and announced-reset block.
    std::uint8_t  buffers{};
    std::uint32_t epochAt{};
    std::uint32_t announcedAt{};
    /// The up rings that carry log records (the others': a duplex channel's bytes, or nobody's).
    std::vector<std::uint32_t> logRings{};
    /// Where the log file stood when it had everything in front of the place.
    uc_log::printer::WrittenLog log{};

    [[nodiscard]] StreamId id() const { return {.serial = serial, .run = run, .token = token}; }

    /// Whether `strings` are the ones of the boot the place stands in: not inside a boot of an image nobody had the
    /// strings of, which goes by without a line (ProbeRtt::begins).
    [[nodiscard]] bool stringsFit() const {
        return between || sameImage(image, BootImage::of(boots, epoch)) != false;
    }

    bool operator==(KeptPlace const&) const = default;
};

namespace placeFile {
    inline constexpr std::string_view heading{"uc_log probe place"};

    inline std::string text(KeptPlace const& p) {
        auto const opt = [](std::optional<std::uint64_t> v) {
            return v ? fmt::format("{}", *v) : std::string{"-"};
        };
        std::string handed;
        for(auto const h : p.handed) { handed += fmt::format(" {}", h); }
        auto const boots
          = p.boots
            ? fmt::format("{:08X} {:08X} {:016X}", p.boots->logged, p.boots->check, p.boots->build)
            : std::string{"-"};
        auto const  image = p.image ? fmt::format("{:08X} {:016X}", p.image->epoch, p.image->build)
                                    : std::string{"-"};
        std::string more;
        for(auto const m : p.more) { more += m != 0 ? " 1" : " 0"; }
        std::string carry;
        for(auto const& ring : p.carry) {
            carry += ' ';
            if(ring.behindHole) { carry += fmt::format("hole:{}:", *ring.behindHole); }
            if(ring.bytes.empty()) { carry += '-'; }
            for(auto const b : ring.bytes) {
                carry += fmt::format("{:02x}", std::to_integer<unsigned>(b));
            }
        }
        std::string rings;
        for(auto const ring : p.logRings) { rings += fmt::format(" {}", ring); }
        std::string ahead;
        for(auto const& [channel, lines] : p.log.ahead) {
            ahead += fmt::format(" {}:{}", channel, lines);
        }
        return fmt::format(
          "{}\nserial {:08X}\nrun {:08X}\nblock {:08X}\ntarget {}\ntoken {:016X}\nhad {}\nnext {}\n"
          "said {}\nhole {}\nsession {}\nepoch {}\nfenced {}\nbetween {}\nboots {}\nread {}\n"
          "handed{}\nmore{}\ncarry{}\nstrings {}\nimage {}\nbuffers {}\nepoch_at {:08X}\n"
          "announced_at {:08X}\nrings{}\nahead{}\nlog {} {}\n",
          heading,
          p.serial,
          p.run,
          p.block,
          p.target,
          p.token,
          opt(p.had),
          opt(p.next),
          opt(p.said),
          opt(p.hole),
          p.session,
          p.epoch,
          p.fenced ? 1 : 0,
          p.between ? 1 : 0,
          boots,
          p.read ? fmt::format("{:08X} {:08X}", p.read->epoch, p.read->logged) : std::string{"-"},
          handed,
          more,
          carry,
          p.strings ? fmt::format("{:016X}", *p.strings) : std::string{"-"},
          image,
          p.buffers,
          p.epochAt,
          p.announcedAt,
          rings,
          ahead,
          p.log.size,
          p.log.file.native().contains('\n') ? std::string{} : p.log.file.native());
    }

    namespace Detail {
        template<typename T>
        bool number(std::string_view text,
                    T&               out,
                    int              base) {
            auto const [end, error] = std::from_chars(text.begin(), text.end(), out, base);
            return !text.empty() && error == std::errc{} && end == text.end();
        }

        // "key value" lines in this order, nothing else
        class Lines {
        public:
            explicit Lines(std::string_view text UC_LOG_LIFETIMEBOUND) : rest_{text} {}

            std::optional<std::string_view> next() {
                auto const end = rest_.find('\n');
                if(end == std::string_view::npos) { return std::nullopt; }
                auto const line = rest_.substr(0, end);
                rest_.remove_prefix(end + 1);
                return line;
            }

            std::optional<std::string_view> value(std::string_view key) {
                auto const line = next();
                if(!line || !line->starts_with(key) || line->size() < key.size() + 1
                   || (*line)[key.size()] != ' ')
                {
                    return std::nullopt;
                }
                return line->substr(key.size() + 1);
            }

            [[nodiscard]] bool done() const { return rest_.empty(); }

        private:
            std::string_view rest_;
        };

        template<typename T>
        bool field(Lines&           lines,
                   std::string_view key,
                   T&               out,
                   int              base) {
            auto const v = lines.value(key);
            return v && number(*v, out, base);
        }

        inline bool optionalField(Lines&                        lines,
                                  std::string_view              key,
                                  std::optional<std::uint64_t>& out) {
            auto const v = lines.value(key);
            if(!v) { return false; }
            if(*v == "-") {
                out.reset();
                return true;
            }
            std::uint64_t n{};
            if(!number(*v, n, 10)) { return false; }
            out = n;
            return true;
        }

        // "-", or the counts' two words and the build id in hexadecimal
        inline bool bootsField(Lines&                    lines,
                               std::optional<BootWords>& out) {
            auto const v = lines.value("boots");
            if(!v) { return false; }
            if(*v == "-") {
                out.reset();
                return true;
            }
            auto const first = v->find(' ');
            auto const last  = v->rfind(' ');
            BootWords  words{};
            if(first == last || !number(v->substr(0, first), words.logged, 16)
               || !number(v->substr(first + 1, last - first - 1), words.check, 16)
               || !number(v->substr(last + 1), words.build, 16))
            {
                return false;
            }
            out = words;
            return true;
        }

        // "-", or the boot's epoch and the count's word in hexadecimal
        inline bool readField(Lines&                   lines,
                              std::optional<ReadBoot>& out) {
            auto const v = lines.value("read");
            if(!v) { return false; }
            if(*v == "-") {
                out.reset();
                return true;
            }
            auto const space = v->find(' ');
            auto&      read  = out.emplace();
            return space != std::string_view::npos && number(v->substr(0, space), read.epoch, 16)
                && number(v->substr(space + 1), read.logged, 16);
        }

        // "-", or the boot's epoch and its build id in hexadecimal
        inline bool imageField(Lines&                    lines,
                               std::optional<BootImage>& out) {
            auto const v = lines.value("image");
            if(!v) { return false; }
            if(*v == "-") {
                out.reset();
                return true;
            }
            auto const space = v->find(' ');
            BootImage  image{};
            if(space == std::string_view::npos || !number(v->substr(0, space), image.epoch, 16)
               || !number(v->substr(space + 1), image.build, 16))
            {
                return false;
            }
            out = image;
            return true;
        }

        // "-", or the catalog's hash in hexadecimal
        inline bool stringsField(Lines&                        lines,
                                 std::optional<std::uint64_t>& out) {
            auto const v = lines.value("strings");
            if(!v) { return false; }
            return *v == "-" || number(*v, out.emplace(), 16);
        }

        // `key`, then words with a space in front of each, every one taken by `take`
        template<typename Take>
        bool words(Lines&           lines,
                   std::string_view key,
                   Take const&      take) {
            auto const line = lines.next();
            if(!line || !line->starts_with(key)) { return false; }
            auto rest = line->substr(key.size());
            while(!rest.empty()) {
                if(rest.front() != ' ') { return false; }
                rest.remove_prefix(1);
                auto const end = std::min(rest.find(' '), rest.size());
                if(!take(rest.substr(0, end))) { return false; }
                rest.remove_prefix(end);
            }
            return true;
        }

        inline bool flag(Lines&           lines,
                         std::string_view key,
                         bool&            out) {
            auto const v = lines.value(key);
            if(!v || (*v != "0" && *v != "1")) { return false; }
            out = *v == "1";
            return true;
        }
    }   // namespace Detail

    /// `text` as a place; nullopt: not this format exactly.
    inline std::optional<KeptPlace> parse(std::string_view text) {
        using namespace Detail;
        Lines     lines{text};
        KeptPlace p{};
        if(lines.next() != std::optional{heading}) { return std::nullopt; }
        auto const target = [&] {
            auto const v = lines.value("target");
            if(!v || v->empty()) { return false; }
            p.target = std::string{*v};
            return true;
        };
        if(!field(lines, "serial", p.serial, 16) || !field(lines, "run", p.run, 16)
           || !field(lines, "block", p.block, 16) || !target()
           || !field(lines, "token", p.token, 16) || !optionalField(lines, "had", p.had)
           || !optionalField(lines, "next", p.next) || !optionalField(lines, "said", p.said)
           || !optionalField(lines, "hole", p.hole) || !field(lines, "session", p.session, 10)
           || !field(lines, "epoch", p.epoch, 10) || !flag(lines, "fenced", p.fenced)
           || !flag(lines, "between", p.between) || !bootsField(lines, p.boots)
           || !readField(lines, p.read))
        {
            return std::nullopt;
        }
        auto const handed = lines.next();
        if(!handed || !handed->starts_with("handed")) { return std::nullopt; }
        auto rest = handed->substr(std::string_view{"handed"}.size());
        while(!rest.empty()) {
            if(rest.front() != ' ') { return std::nullopt; }
            rest.remove_prefix(1);
            auto const    end = std::min(rest.find(' '), rest.size());
            std::uint32_t h{};
            if(!number(rest.substr(0, end), h, 10)) { return std::nullopt; }
            p.handed.push_back(h);
            rest.remove_prefix(end);
        }
        auto const more = lines.next();
        if(!more || !more->starts_with("more")) { return std::nullopt; }
        rest = more->substr(std::string_view{"more"}.size());
        while(!rest.empty()) {
            if(rest.size() < 2 || rest[0] != ' ' || (rest[1] != '0' && rest[1] != '1')) {
                return std::nullopt;
            }
            p.more.push_back(rest[1] == '1' ? 1U : 0U);
            rest.remove_prefix(2);
        }
        // "carry", then a word per up ring: "-" (nothing unfinished), or the bytes in hexadecimal; behind a hole
        // "hole:<bytes dropped>:" in front of either
        auto const carry = lines.next();
        if(!carry || !carry->starts_with("carry")) { return std::nullopt; }
        rest = carry->substr(std::string_view{"carry"}.size());
        while(!rest.empty()) {
            if(rest.front() != ' ') { return std::nullopt; }
            rest.remove_prefix(1);
            auto const                  end  = std::min(rest.find(' '), rest.size());
            auto                        word = rest.substr(0, end);
            uc_log::printer::Unfinished ring{};
            if(constexpr std::string_view hole{"hole:"}; word.starts_with(hole)) {
                word.remove_prefix(hole.size());
                auto const colon = std::min(word.find(':'), word.size());
                if(!number(word.substr(0, colon), ring.behindHole.emplace(), 10)) {
                    return std::nullopt;
                }
                word.remove_prefix(std::min(colon + 1, word.size()));
            }
            if(word != "-") {
                if(word.empty() || word.size() % 2 != 0) { return std::nullopt; }
                for(std::size_t i = 0; i != word.size(); i += 2) {
                    std::uint8_t b{};
                    if(!number(word.substr(i, 2), b, 16)) { return std::nullopt; }
                    ring.bytes.push_back(std::byte{b});
                }
            }
            p.carry.push_back(std::move(ring));
            rest.remove_prefix(end);
        }
        if(!stringsField(lines, p.strings) || !imageField(lines, p.image)
           || !field(lines, "buffers", p.buffers, 10) || !field(lines, "epoch_at", p.epochAt, 16)
           || !field(lines, "announced_at", p.announcedAt, 16)
           || !words(
             lines,
             "rings",
             [&p](std::string_view word) { return number(word, p.logRings.emplace_back(), 10); })
           || !words(lines,
                     "ahead",
                     [&p](std::string_view word) {
                         auto const    colon = word.find(':');
                         std::size_t   channel{};
                         std::uint64_t count{};
                         if(colon == std::string_view::npos
                            || !number(word.substr(0, colon), channel, 10)
                            || !number(word.substr(colon + 1), count, 10))
                         {
                             return false;
                         }
                         p.log.ahead[channel] = count;
                         return true;
                     }))
        {
            return std::nullopt;
        }
        auto const log   = lines.value("log").value_or(std::string_view{});
        auto const space = log.find(' ');
        if(space == std::string_view::npos || !number(log.substr(0, space), p.log.size, 10)) {
            return std::nullopt;
        }
        p.log.file = std::filesystem::path{log.substr(space + 1)};
        if(!lines.done() || p.token == 0) { return std::nullopt; }
        return p;
    }
}   // namespace placeFile

/// What a killed printer left behind its place (PlaceKeeper::recover).
struct KilledPrinter {
    KeptPlace                 place{};
    std::vector<JournalBlock> blocks{};   // behind the place, in order
    /// By log channel: the first lines behind the place that are in its log file.
    uc_log::printer::LineCounts written{};
    std::uint64_t
      cut{};   // the bytes of the row its last write broke off in, taken out of that file
    /// The catalog the blocks are decoded with; nullopt: none is there, or not the one the place names.
    std::optional<std::filesystem::path> strings{};
};

class PlaceKeeper {
public:
    /// How long a start waits for the lock of a printer that is just going (a killed one's is the kernel's to free).
    static constexpr std::chrono::milliseconds lockWait{2000};

    /// `file`: where the place is kept (its name, in the log directory the printer starts with); empty: nowhere.
    /// `target`: the printer's name of the target, kept with the place. `journalSegment`, `journalTotal`: Journal.hpp.
    PlaceKeeper(std::filesystem::path file,
                std::string           target,
                std::size_t           journalSegment = Journal::defaultSegment,
                std::size_t           journalTotal   = Journal::defaultTotal)
      : file_{std::move(file)}
      , target_{std::move(target)}
      , journal_{journalSegment,
                 journalTotal} {
        std::ranges::replace(target_, '\n', ' ');   // the file's lines
    }

    PlaceKeeper(PlaceKeeper const&)            = delete;
    PlaceKeeper& operator=(PlaceKeeper const&) = delete;

    ~PlaceKeeper() {
        // a printer that ended wrote all it received: its journal has nothing for the next one
        if(stored_ && journal_.id() == stored_->id()) {
            if(auto const had = stored_->had) { journal_.end(*had); }
        }
        unlock();
    }

    [[nodiscard]] std::filesystem::path file() const {
        std::scoped_lock<std::mutex> const lock{mutex_};
        return file_;
    }

    [[nodiscard]] std::string const& target() const UC_LOG_LIFETIMEBOUND { return target_; }

    /// What the file held, the first time this is asked (nullopt every time after, and without a file): the place,
    /// or what it was instead - a sentence for the person. Behind recover(): the place replayed() said.
    std::optional<std::expected<KeptPlace,
                                std::string>>
    takeFile() {
        std::scoped_lock<std::mutex> const lock{mutex_};
        read();
        return std::exchange(found_, std::nullopt);
    }

    /// What takeFile() will give, left there; nullptr: no place.
    [[nodiscard]] KeptPlace const* offered() {
        std::scoped_lock<std::mutex> const lock{mutex_};
        read();
        return found_ && found_->has_value() ? &**found_ : nullptr;
    }

    /// What the printer before left behind its place, where it was killed; nullopt: nothing. `log`: where this
    /// printer's own log file stands - the place is kept with it, and with the lines counted as written, before this
    /// returns: the caller may write lines of the blocks from then on, and be killed. (Where the place cannot be kept - a
    /// full disk, no `log` - it goes on all the same: lines it writes then may come twice should it be killed too.)
    std::optional<KilledPrinter> recover(std::optional<uc_log::printer::WrittenLog> const& log) {
        std::scoped_lock<std::mutex> const lock{mutex_};
        read();
        if(file_.empty() || !found_ || !found_->has_value()) { return std::nullopt; }
        auto& place  = **found_;
        auto  blocks = journal_.open(file_, place.id());
        std::erase_if(blocks, [&place](JournalBlock const& b) {
            return place.had && b.position <= *place.had;
        });
        auto tail = uc_log::printer::rttlog::tailBehind(place.log.file, place.log.size);
        if(blocks.empty()) { return std::nullopt; }
        for(auto const& [channel, lines] : place.log.ahead) { tail.rows[channel] += lines; }
        KilledPrinter killed{.place   = place,
                             .blocks  = std::move(blocks),
                             .written = std::move(tail.rows),
                             .cut     = tail.cut,
                             .strings = stringsOf(place)};
        if(log) {
            place.log       = absolute(*log);
            place.log.ahead = killed.written;
            store(place);
        }
        return killed;
    }

    /// The lines of recover()'s blocks are in this printer's log file: the stream goes on behind them, at `place`, with
    /// `rest` - from the first boot on that is not known to be the place's image (takeRest()). (Not stored: what
    /// recover() stored counts the lines as rows of that file, should this printer be killed before begin().)
    void replayed(KeptPlace                 place,
                  std::vector<JournalBlock> rest) {
        std::scoped_lock<std::mutex> const lock{mutex_};
        found_ = std::move(place);
        rest_  = std::move(rest);
    }

    /// How much of the hole in the stream between `from` and `to` was not said yet (saidHole), by this printer or one
    /// before: 0 where all of it was.
    [[nodiscard]] std::uint64_t unsaid(std::uint64_t from,
                                       std::uint64_t to) {
        std::scoped_lock<std::mutex> const lock{mutex_};
        read();
        from = std::max(from, hole_.value_or(0));
        return to > from ? to - from : 0;
    }

    /// The hole that ends at `position` is said now, with its size: the place's file has that from here on - the place
    /// may stand in front of the hole for some printers more that are killed, and each of them finds it.
    void saidHole(std::uint64_t position) {
        std::scoped_lock<std::mutex> const lock{mutex_};
        hole_ = std::max(hole_.value_or(0), position);
        if(!stored_) { return; }   // (the next place stored has it)
        auto place = *stored_;
        place.hole = hole_;
        store(place);
    }

    /// The blocks behind the place takeFile() gave that the killed printer had received, in order: the probe has
    /// forgotten them.
    std::vector<JournalBlock> takeRest() {
        std::scoped_lock<std::mutex> const lock{mutex_};
        return std::exchange(rest_, {});
    }

    /// The place is not its printer's any more: the file's is not taken (takeFile answers nothing from now on) and
    /// removed with its journal and catalog, no snapshot taken before counts - the next place is kept from its
    /// beginning. Every line of it is written (the caller's part), or lost with a printer killed behind this.
    void forget() {
        std::scoped_lock<std::mutex> const lock{mutex_};
        read_ = true;
        found_.reset();
        snapshots_.clear();
        stored_.reset();
        if(file_.empty()) { return; }
        // the place first: files of a journal without it are nobody's
        std::error_code error;
        std::filesystem::remove(file_, error);   // (none there: nothing to remove)
        Journal::removeAll(file_);
    }

    /// A source reads the stream `id` from here on - said before it takes a block of it: what it receives goes into
    /// the journal from the first block on, also in front of begin() (a source that looks whose boot comes next takes
    /// blocks to find out). Another stream than before: no snapshot taken before counts any more.
    void reads(StreamId const& id) {
        std::scoped_lock<std::mutex> const lock{mutex_};
        readsStream(id);
    }

    /// A session begins at `place`, everything in front of it in the log (`log`: where that stands; nullopt: not
    /// written, the place is kept with a later snapshot). For a new place - another token - its journal begins.
    void begin(KeptPlace                                         place,
               std::optional<uc_log::printer::WrittenLog> const& log) {
        std::scoped_lock<std::mutex> const lock{mutex_};
        readsStream(place.id());
        place.target = target_;
        place.hole   = hole_;
        if(!log || file_.empty()) { return; }
        place.log = absolute(*log);
        if(place != stored_) { store(place); }
    }

    /// The catalog what comes from now on is decoded with, a copy of it kept beside the place for a printer that
    /// recovers it: what the place names it by.
    std::uint64_t keepStrings(std::string_view text) {
        std::scoped_lock<std::mutex> const lock{mutex_};
        auto const                         hash = hashOf(text);
        if(file_.empty()) { return hash; }
        auto const      path = stringsPath(file_, hash);
        std::error_code error;
        if(std::filesystem::exists(path, error)) { return hash; }
        auto const next = withSuffix(path, ".new");
        bool       ok{};
        {
            std::ofstream out{next, std::ios::binary | std::ios::trunc};
            out << text;
            out.flush();
            ok = out.good();
        }
        if(ok) { std::filesystem::rename(next, path, error); }
        if(!ok || error) {
            std::filesystem::remove(next, error);
            say(
              fmt::format("writing {} failed: the log a killed printer leaves could not be decoded",
                          path.string()));
        }
        return hash;
    }

    /// The copy of the catalog `place` names; nullopt: there is none, or it is another text.
    [[nodiscard]] std::optional<std::filesystem::path> strings(KeptPlace const& place) const {
        std::scoped_lock<std::mutex> const lock{mutex_};
        return stringsOf(place);
    }

    [[nodiscard]] static std::uint64_t hashOf(std::string_view text) {
        std::uint64_t hash{0xCBF2'9CE4'8422'2325};   // FNV-1a
        for(char const c : text) {
            hash ^= static_cast<std::uint8_t>(c);
            hash *= 0x0000'0100'0000'01B3;
        }
        return hash;
    }

    /// A block of the place's stream received: in the journal with the next journal().
    void received(std::uint64_t              position,
                  std::span<std::byte const> frame) {
        std::scoped_lock<std::mutex> const lock{mutex_};
        if(current_ && journal_.id() == current_) { journal_.add(position, frame); }
    }

    /// The blocks received are handed to the kernel: from here on the probe may be told of them and the decoder may
    /// have them. What the journal could not take is said (takeTrouble) and goes on without it.
    void journal() {
        std::scoped_lock<std::mutex> const lock{mutex_};
        if(auto const said = journal_.write()) { say(*said); }
    }

    /// The place as it stands with every block handed to the decoder so far: its number, for written().
    std::uint64_t snapshot(KeptPlace place) {
        std::scoped_lock<std::mutex> const lock{mutex_};
        auto const                         number = ++snapshotNumbers_;
        place.target                              = target_;
        snapshots_.push_back(Snapshot{.number = number, .place = std::move(place)});
        return number;
    }

    /// Everything the reader made of the bytes handed out until snapshot `number` is in the log file, which stands at
    /// `log`; `unfinished` (by up ring): of them, what the decoder still holds. Called in the snapshots' order, on
    /// whatever thread writes the log; puts the place, with those bytes, into the file beside the log file.
    void written(std::uint64_t                                   number,
                 std::vector<uc_log::printer::Unfinished> const& unfinished,
                 uc_log::printer::WrittenLog const&              log) {
        std::scoped_lock<std::mutex> const lock{mutex_};
        while(!snapshots_.empty() && snapshots_.front().number < number) { snapshots_.pop_front(); }
        if(snapshots_.empty() || snapshots_.front().number != number) { return; }
        auto snapshot = std::move(snapshots_.front());
        snapshots_.pop_front();
        auto& place = snapshot.place;
        place.carry.assign(place.handed.size(), {});
        for(std::size_t i = 0; i != std::min(unfinished.size(), place.carry.size()); ++i) {
            place.carry[i] = unfinished[i];
        }
        if(file_.empty()) { return; }
        auto const directory = log.file.parent_path();
        place.log            = absolute(log);
        place.hole           = hole_;
        if(!log.file.empty() && directory != file_.parent_path() && directory != refused_) {
            moveTo(directory, place);
        } else if(place != stored_) {
            store(place);
        }
    }

    /// What could not be written since this was asked last, a sentence at a time (each said once an episode).
    std::optional<std::string> takeTrouble() {
        std::scoped_lock<std::mutex> const lock{mutex_};
        if(trouble_.empty()) { return std::nullopt; }
        auto out = std::move(trouble_.front());
        trouble_.pop_front();
        return out;
    }

private:
    struct Snapshot {
        std::uint64_t number{};
        KeptPlace     place{};
    };

    static std::filesystem::path withSuffix(std::filesystem::path path,
                                            std::string_view      suffix) {
        path += suffix;
        return path;
    }

    static std::filesystem::path stringsPath(std::filesystem::path const& place,
                                             std::uint64_t                hash) {
        return withSuffix(place, fmt::format(".strings.{:016X}", hash));
    }

    static uc_log::printer::WrittenLog absolute(uc_log::printer::WrittenLog log) {
        std::error_code error;
        if(auto whole = std::filesystem::absolute(log.file, error); !log.file.empty() && !error) {
            log.file = std::move(whole);
        }
        return log;
    }

    // ---- under mutex_
    void readsStream(StreamId const& id) {
        if(current_ != id) { snapshots_.clear(); }
        if(holeIn_ != id) { hole_.reset(); }
        holeIn_  = id;
        current_ = id;
    }

    void say(std::string text) { trouble_.push_back(std::move(text)); }

    [[nodiscard]] std::optional<std::filesystem::path> stringsOf(KeptPlace const& place) const {
        if(!place.strings || file_.empty()) { return std::nullopt; }
        auto          path = stringsPath(file_, *place.strings);
        std::ifstream in{path, std::ios::binary};
        if(!in) { return std::nullopt; }
        std::string const text{std::istreambuf_iterator<char>{in}, {}};
        if(hashOf(text) != *place.strings) { return std::nullopt; }
        return path;
    }

    // the file, once: into found_
    void read() {
        if(std::exchange(read_, true) || file_.empty()) { return; }
        if(!lockWithin(lockWait)) {
            say(
              fmt::format("another printer keeps its place in {}: this one keeps none (killed, it "
                          "loses what it had received and not written)",
                          file_.string()));
            file_.clear();
            return;
        }
        std::ifstream in{file_, std::ios::binary};
        if(!in) {   // none yet
            Journal::removeAll(file_);
            return;
        }
        std::ostringstream text;
        text << in.rdbuf();
        if(auto place = placeFile::parse(text.str())) {
            hole_   = place->hole;
            holeIn_ = place->id();
            found_  = std::move(*place);
            return;
        }
        found_
          = std::unexpected{fmt::format("{} holds no place this printer can read", file_.string())};
    }

    bool lockWithin(std::chrono::milliseconds most) {
        auto const deadline = uc_log::printer::Clock::now() + most;
        auto const path     = withSuffix(file_, ".lock");
        while(true) {
            int const fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
            // (a directory that takes no file: the place's own write says it)
            if(fd < 0) { return true; }
            if(::flock(fd, LOCK_EX | LOCK_NB) == 0) {
                unlock();
                lock_ = fd;
                return true;
            }
            ::close(fd);
            if(uc_log::printer::Clock::now() >= deadline) { return false; }
            uc_log::printer::Clock::sleep_for(std::chrono::milliseconds{20});
        }
    }

    void unlock() {
        if(lock_ >= 0) { ::close(lock_); }
        lock_ = -1;
    }

    // The log goes on in another directory: what is kept beside it goes along - all of it there before the place
    // is, and gone here only then, so a kill leaves one whole set. Where that directory is another printer's or cannot
    // take it, it stays here: the place names its log file.
    void moveTo(std::filesystem::path const& directory,
                KeptPlace const&             place) {
        auto const from = file_;
        auto const lock = std::exchange(lock_, -1);
        file_           = directory / from.filename();
        bool moves      = lockWithin({}) && journal_.copyTo(file_);
        if(moves && place.strings) {
            std::error_code error;
            std::filesystem::copy_file(stringsPath(from, *place.strings),
                                       stringsPath(file_, *place.strings),
                                       std::filesystem::copy_options::overwrite_existing,
                                       error);   // (none here: none there)
        }
        if(moves && journal_.id()) { static_cast<void>(journal_.open(file_, *journal_.id())); }
        if(moves && store(place)) {
            std::error_code error;
            std::filesystem::remove(from, error);
            Journal::removeAll(from);
            removeStringsBut(from, std::nullopt);
            if(lock >= 0) { ::close(lock); }
            return;
        }
        Journal::removeAll(file_);
        unlock();
        lock_ = lock;
        file_ = from;
        if(journal_.id()) { static_cast<void>(journal_.open(file_, *journal_.id())); }
        refused_ = directory;
        say(fmt::format(
          "the place and the journal of this log stay in {}: {} cannot take them, or is "
          "another printer's",
          file_.parent_path().string(),
          directory.string()));
        if(place != stored_) { store(place); }
    }

    // the copies of catalogs beside `file`, but the one `keep` names
    static void removeStringsBut(std::filesystem::path const&        file,
                                 std::optional<std::uint64_t> const& keep) {
        auto const      prefix = file.filename().string() + ".strings.";
        auto const      stays  = keep ? stringsPath(file, *keep) : std::filesystem::path{};
        std::error_code error;
        std::vector<std::filesystem::path> gone;
        for(std::filesystem::directory_iterator it{file.parent_path(), error};
            !error && it != std::filesystem::directory_iterator{};
            it.increment(error))
        {
            if(it->path().filename().string().starts_with(prefix) && it->path() != stays) {
                gone.push_back(it->path());
            }
        }
        for(auto const& path : gone) { std::filesystem::remove(path, error); }
    }

    // the file replaced whole, and the journal after it: what the place covers goes
    bool store(KeptPlace const& place) {
        auto const      next = withSuffix(file_, ".new");
        bool            ok{};
        std::error_code error;
        {
            std::ofstream out{next, std::ios::binary | std::ios::trunc};
            out << placeFile::text(place);
            out.flush();
            ok = out.good();
        }
        if(ok) { std::filesystem::rename(next, file_, error); }
        if(!ok || error) {
            if(!std::exchange(failing_, true)) {
                say(fmt::format(
                  "writing {} failed{}: a printer started after this one begins a new place",
                  file_.string(),
                  error ? fmt::format(" ({})", error.message()) : std::string{}));
            }
            return false;
        }
        failing_ = false;
        if(!stored_ || stored_->strings != place.strings) {
            removeStringsBut(file_, place.strings);
        }
        stored_ = place;
        if(journal_.id() != place.id()) {
            journal_.begin(file_, place.id());
        } else if(place.had) {
            journal_.covered(*place.had);
        }
        return true;
    }

    std::filesystem::path file_;
    std::string           target_;
    Journal               journal_;
    mutable std::mutex    mutex_;
    int                   lock_{-1};    // the lock file, held
    std::filesystem::path refused_{};   // the log's directory that did not take the place
    bool                  read_{};
    std::optional<std::expected<KeptPlace, std::string>>
                                 found_{};   // what the file held, until it is taken
    std::vector<JournalBlock>    rest_{};    // with it: blocks behind it, received and not decoded
    std::optional<StreamId>      current_{};   // the stream the source reads (reads())
    std::deque<Snapshot>         snapshots_{};
    std::uint64_t                snapshotNumbers_{};
    std::deque<std::string>      trouble_{};
    bool                         failing_{};
    std::optional<KeptPlace>     stored_{};   // what the file holds
    std::optional<std::uint64_t> hole_{};     // KeptPlace::hole ...
    std::optional<StreamId>      holeIn_{};   // ... in this stream
};

}   // namespace uc_log::probe
