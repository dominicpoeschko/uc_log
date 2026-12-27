#pragma once
// Where the log file stands once everything given to the log until a point is in it: what a place in a probe's stream
// (uc_log/probe/PlaceKeeper.hpp) is kept with, so that a printer started after one that was killed knows which lines
// behind the place are in the log already.
//
// The merge of the channels by target time (TimeDelayedQueue) keeps each channel's lines in the order they were given.
// So the rows of one channel in the file are always the first ones of that channel's lines, whatever the merge did
// between the channels, and a number per channel says all: the lines of it that were given behind the point and are in
// the file already (`ahead`), and the rows of it that stand behind `size`.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>

namespace uc_log::printer {

/// By log channel: a number of lines.
using LineCounts = std::map<std::size_t, std::uint64_t>;

struct WrittenLog {
    std::filesystem::path
      file{};   // the log file that takes the next row; what was given until the point is written
    std::uint64_t size{};    // its bytes then: the end of a row
    LineCounts    ahead{};   // lines given behind the point that were written in front of it
    bool          operator==(WrittenLog const&) const = default;
};

}   // namespace uc_log::printer
