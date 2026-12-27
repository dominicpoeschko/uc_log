#pragma once
// The blocks of a probe's RTT stream a printer has received and may not have in its log file yet, kept beside its place
// (PlaceKeeper.hpp): what a printer that is killed leaves for the next one.
//
// A printer tells the probe what it received (StreamAck), and the probe forgets it then; its lines wait in the
// printer for the merge of the channels by target time before they are rows of the log file. So a block is written
// here BEFORE it is acknowledged, and before a byte of it goes to the decoder: whatever a killed printer had, the
// next one finds here, or gets from the probe again. Written means handed to the kernel with write(2): a process
// that is killed loses nothing of that, a machine that loses power may (nothing is synced to the disk). Not a mapped
// file: a page of one that the file system cannot place (a full disk) is a SIGBUS in the printer, a write() is an error.
//
// Files: `<place>.journal.<n>`, numbered upwards: a line that says whose stream it is, then a record a block - the
// frame's length, its position in the stream and a CRC-32 of those and the frame, low byte first, then the frame as
// the probe sent it. The next file begins once one holds segmentBytes; a file is removed once the place in the place's
// file covers it. What a kill cut at a file's end fails its length or its CRC and is no block: its write() had not
// returned, so the probe was not told of it.
//
// At most totalBytes in all: while the log file cannot be written the place stands still and nothing is covered. What
// does not fit, or a write that fails, is said once an episode and not kept - the log goes on, and where the printer
// is killed then, the next one says how much of the stream went with it (Replay.hpp, ProbeRtt.hpp).
#include "uc_log/detail/Lifetimebound.hpp"
#include "uc_log/printer/HexImage.hpp"
#include "uc_log/probe/Wire.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <ios>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace uc_log::probe {

/// Whose stream: the place's probe, that probe's run and the place's token.
struct StreamId {
    std::uint32_t serial{};
    std::uint32_t run{};
    std::uint64_t token{};
    bool          operator==(StreamId const&) const = default;
};

/// A block of the pump as the probe sent it: its place in the stream, and its frame.
struct JournalBlock {
    std::uint64_t          position{};
    std::vector<std::byte> frame{};

    /// Where the block behind it begins (Wire.hpp Block::position counts the frames' bytes).
    [[nodiscard]] std::uint64_t next() const { return position + frame.size(); }

    bool operator==(JournalBlock const&) const = default;
};

namespace journalFile {
    inline constexpr std::string_view heading{"uc_log probe journal"};
    inline constexpr std::size_t      recordHeader{4 + 8 + 4};
    /// No frame of the probe is as long (a guard for the reader, in front of its CRC).
    inline constexpr std::size_t frameMost{std::size_t{1} << 20U};

    inline std::string headerLine(StreamId const& id) {
        // (the frames are read back with the protocol they were written with alone)
        return fmt::format("{} {:016X} {:08X} {:08X} {:016X}\n",
                           heading,
                           schemaHash,
                           id.serial,
                           id.run,
                           id.token);
    }

    namespace Detail {
        template<typename T>
        void put(std::vector<std::byte>& out,
                 T                       value) {
            for(std::size_t i = 0; i != sizeof(T); ++i) {
                out.push_back(static_cast<std::byte>((value >> (8U * i)) & 0xFFU));
            }
        }

        template<typename T>
        T get(std::span<std::byte const> in) {
            T value{};
            for(std::size_t i = 0; i != sizeof(T); ++i) {
                value = static_cast<T>(value | (std::to_integer<T>(in[i]) << (8U * i)));
            }
            return value;
        }

        inline std::uint32_t crc(std::span<std::byte const> lengthAndPosition,
                                 std::span<std::byte const> frame) {
            return uc_log::printer::crc32(frame, uc_log::printer::crc32(lengthAndPosition));
        }
    }   // namespace Detail

    inline void append(std::vector<std::byte>&    out,
                       std::uint64_t              position,
                       std::span<std::byte const> frame) {
        auto const at = out.size();
        Detail::put(out, static_cast<std::uint32_t>(frame.size()));
        Detail::put(out, position);
        Detail::put(out, Detail::crc(std::span{out}.subspan(at), frame));
        out.insert(out.end(), frame.begin(), frame.end());
    }

    /// The blocks of a journal file of `id`'s stream, up to the first record that is not whole; nullopt: not one of
    /// that stream.
    inline std::optional<std::vector<JournalBlock>> parse(std::span<std::byte const> file,
                                                          StreamId const&            id) {
        auto const header = headerLine(id);
        if(file.size() < header.size()
           || !std::ranges::equal(file.first(header.size()), std::as_bytes(std::span{header})))
        {
            return std::nullopt;
        }
        std::vector<JournalBlock> out;
        auto                      rest = file.subspan(header.size());
        while(rest.size() >= recordHeader) {
            auto const size     = Detail::get<std::uint32_t>(rest);
            auto const position = Detail::get<std::uint64_t>(rest.subspan(4));
            auto const sum      = Detail::get<std::uint32_t>(rest.subspan(12));
            if(size > frameMost || rest.size() - recordHeader < size) { break; }
            auto const frame = rest.subspan(recordHeader, size);
            if(Detail::crc(rest.first(12), frame) != sum) { break; }
            out.push_back(JournalBlock{
              .position = position,
              .frame    = {frame.begin(), frame.end()}
            });
            rest = rest.subspan(recordHeader + size);
        }
        return out;
    }
}   // namespace journalFile

class Journal {
public:
    static constexpr std::size_t defaultSegment{std::size_t{1} << 20U};
    static constexpr std::size_t defaultTotal{std::size_t{16} << 20U};

    explicit Journal(std::size_t segmentBytes = defaultSegment,
                     std::size_t totalBytes   = defaultTotal)
      : segmentBytes_{segmentBytes}
      , totalBytes_{totalBytes} {}

    Journal(Journal const&)            = delete;
    Journal& operator=(Journal const&) = delete;

    ~Journal() { closeFile(); }

    /// A stream from its beginning, its files named behind `place`: none of what files there held before is kept.
    void begin(std::filesystem::path const& place,
               StreamId const&              id) {
        static_cast<void>(open(place, id));
        while(!files_.empty()) { removeFront(); }
    }

    /// The stream `id` as the files behind `place` have it: its blocks in order. What is written from now on goes into
    /// files behind them; files of another stream are removed.
    std::vector<JournalBlock> open(std::filesystem::path const& place,
                                   StreamId const&              id) {
        closeFile();
        files_.clear();
        pending_.clear();
        total_ = 0;
        id_    = id;
        base_  = place;
        std::vector<JournalBlock> out;
        for(auto const& [number, path] : found(place)) {
            number_     = std::max(number_, number);
            auto blocks = read(path, id);
            if(!blocks) {
                std::error_code error;
                std::filesystem::remove(path, error);
                continue;
            }
            std::error_code error;
            auto const      size = std::filesystem::file_size(path, error);
            files_.push_back(File{.path = path,
                                  .size = error ? std::size_t{} : static_cast<std::size_t>(size),
                                  .last = blocks->empty() ? std::optional<std::uint64_t>{}
                                                          : blocks->back().position});
            total_ += files_.back().size;
            std::ranges::move(*blocks, std::back_inserter(out));
        }
        return out;
    }

    [[nodiscard]] std::optional<StreamId> const& id() const UC_LOG_LIFETIMEBOUND { return id_; }

    /// A block received: written by the next write().
    void add(std::uint64_t              position,
             std::span<std::byte const> frame) {
        journalFile::append(pending_, position, frame);
        pendingLast_ = position;
    }

    /// What was added is in the file (handed to the kernel) - or it is not and is not kept, which the sentence for the
    /// person says: once when that begins, once when it ends.
    std::optional<std::string> write() {
        if(pending_.empty()) { return std::nullopt; }
        auto const why = writePending();
        pending_.clear();
        if(why.empty()) {
            if(!std::exchange(failing_, false)) { return std::nullopt; }
            return fmt::format(
              "{} is written again: what this printer receives from now on is kept "
              "for the next one, should this one be killed",
              name());
        }
        if(std::exchange(failing_, true)) { return std::nullopt; }
        return fmt::format(
          "{}: {} - the log goes on, but a printer killed now loses what it "
          "received and had not written yet",
          name(),
          why);
    }

    /// The place's file covers the stream up to the block at `position`: the files that hold nothing behind it go.
    /// The one being written stays until it is full.
    void covered(std::uint64_t position) {
        while(!files_.empty() && files_.front().last.value_or(0) <= position) {
            if(files_.size() == 1 && fd_ >= 0 && files_.front().size < segmentBytes_) { return; }
            removeFront();
        }
    }

    /// The printer ends with its place at `position`: no file is left where it covers them all.
    void end(std::uint64_t position) noexcept {
        if(std::ranges::all_of(
             files_,
             [position](File const& f) { return f.last.value_or(0) <= position; }))
        {
            while(!files_.empty()) { removeFront(); }
        }
    }

    /// Every file of any stream behind `place`, removed.
    static void removeAll(std::filesystem::path const& place) {
        for(auto const& [number, path] : found(place)) {
            std::error_code error;
            std::filesystem::remove(path, error);
        }
    }

    /// The files copied behind `place` (another directory); false: not all of them (what was copied is removed).
    [[nodiscard]] bool copyTo(std::filesystem::path const& place) const {
        removeAll(place);
        for(auto const& file : files_) {
            auto to = place;
            to += file.path.filename().native().substr(base_.filename().native().size());
            std::error_code error;
            std::filesystem::copy_file(file.path, to, error);
            if(error) {
                removeAll(place);
                return false;
            }
        }
        return true;
    }

    /// The bytes of its files.
    [[nodiscard]] std::size_t size() const { return total_; }

private:
    struct File {
        std::filesystem::path        path{};
        std::size_t                  size{};
        std::optional<std::uint64_t> last{};   // the position of its last block
    };

    // the journal files behind `place`, by their numbers
    static std::vector<std::pair<std::uint64_t,
                                 std::filesystem::path>>
    found(std::filesystem::path const& place) {
        std::vector<std::pair<std::uint64_t, std::filesystem::path>> out;
        auto const      prefix = place.filename().string() + suffix;
        std::error_code error;
        for(std::filesystem::directory_iterator it{place.parent_path(), error};
            !error && it != std::filesystem::directory_iterator{};
            it.increment(error))
        {
            auto const name = it->path().filename().string();
            if(!name.starts_with(prefix)) { continue; }
            auto const    digits = std::string_view{name}.substr(prefix.size());
            auto const    last   = std::to_address(digits.end());
            std::uint64_t number{};
            auto const [end, why] = std::from_chars(std::to_address(digits.begin()), last, number);
            if(why != std::errc{} || end != last) { continue; }
            out.emplace_back(number, it->path());
        }
        std::ranges::sort(out);
        return out;
    }

    static std::optional<std::vector<JournalBlock>> read(std::filesystem::path const& path,
                                                         StreamId const&              id) {
        std::ifstream in{path, std::ios::binary};
        if(!in) { return std::nullopt; }
        std::string const text{std::istreambuf_iterator<char>{in}, {}};
        return journalFile::parse(std::as_bytes(std::span{text}), id);
    }

    [[nodiscard]] std::string name() const { return base_.string() + std::string{suffix}; }

    // why not; empty: written
    std::string writePending() {
        if(!id_) { return "no stream"; }
        if(total_ + pending_.size() > totalBytes_) {
            return fmt::format("{} KiB wait for the log file, no more are kept",
                               totalBytes_ / std::size_t{1024});
        }
        if(fd_ < 0 || files_.back().size >= segmentBytes_) {
            if(auto why = nextFile(*id_); !why.empty()) { return why; }
        }
        auto& file = files_.back();
        auto  why  = writeAll(pending_);
        if(!why.empty()) {
            // back to the last whole record; where that fails too, the file ends here and the next one goes on
            if(::ftruncate(fd_, static_cast<off_t>(file.size)) != 0) { closeFile(); }
            return why;
        }
        file.size += pending_.size();
        file.last = pendingLast_;
        total_ += pending_.size();
        return {};
    }

    std::string nextFile(StreamId const& id) {
        closeFile();
        auto path = base_;
        path += fmt::format("{}{}", suffix, ++number_);
        fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
        if(fd_ < 0) { return failure(errno); }
        auto const header = journalFile::headerLine(id);
        auto       why    = writeAll(std::as_bytes(std::span{header}));
        if(!why.empty()) {
            closeFile();
            std::error_code error;
            std::filesystem::remove(path, error);
            return why;
        }
        files_.push_back(File{.path = std::move(path), .size = header.size(), .last = {}});
        total_ += header.size();
        return {};
    }

    std::string writeAll(std::span<std::byte const> bytes) {
        while(!bytes.empty()) {
            auto const n = ::write(fd_, bytes.data(), bytes.size());
            if(n < 0 && errno == EINTR) { continue; }
            if(n <= 0) { return failure(n < 0 ? errno : ENOSPC); }
            bytes = bytes.subspan(static_cast<std::size_t>(n));
        }
        return {};
    }

    static std::string failure(int error) {
        return fmt::format("writing it failed: {} (errno {})",
                           std::generic_category().message(error),
                           error);
    }

    void removeFront() noexcept {
        if(files_.size() == 1) { closeFile(); }
        std::error_code error;
        std::filesystem::remove(files_.front().path, error);
        total_ -= files_.front().size;
        files_.pop_front();
    }

    void closeFile() {
        if(fd_ >= 0) { ::close(fd_); }
        fd_ = -1;
    }

    static constexpr std::string_view suffix{".journal."};

    std::size_t             segmentBytes_;
    std::size_t             totalBytes_;
    std::filesystem::path   base_{};
    std::optional<StreamId> id_{};
    std::uint64_t           number_{};
    std::deque<File>        files_{};
    int                     fd_{-1};   // files_.back(), while it is written
    std::size_t             total_{};
    std::vector<std::byte>  pending_{};
    std::uint64_t           pendingLast_{};
    bool                    failing_{};
};

}   // namespace uc_log::probe
