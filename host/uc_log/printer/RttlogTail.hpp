#pragma once
// The end of a .rttlog a printer left when it was killed: its rows behind a point, counted by channel, and the row its
// last write broke off in taken out.

#include "uc_log/printer/RttlogRows.hpp"
#include "uc_log/printer/WrittenLog.hpp"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>

namespace uc_log::printer::rttlog {

struct Tail {
    LineCounts    rows{};   // behind the point, whole, by channel
    std::uint64_t cut{};    // the bytes of the row that was not whole
};

/// The rows of `file` behind its first `size` bytes (the end of a row). A row without its newline at the end - a kill
/// inside the write - is cut off the file. No such file: none.
inline Tail tailBehind(std::filesystem::path const& file,
                       std::uint64_t                size) {
    Tail        tail{};
    std::string text;
    {
        std::ifstream in{file, std::ios::binary};
        if(!in || !in.seekg(static_cast<std::streamoff>(size))) { return tail; }
        text.assign(std::istreambuf_iterator<char>{in}, {});
    }
    std::string_view rest{text};
    for(auto end = rest.find('\n'); end != std::string_view::npos; end = rest.find('\n')) {
        auto const line = rest.substr(0, end);
        rest.remove_prefix(end + 1);
        auto const row = fields(line);
        if(!row || row->size() != columnCount) { continue; }
        auto const& digits = at(*row, Column::channel);
        std::size_t channel{};
        auto const [stop, error] = std::from_chars(std::to_address(digits.begin()),
                                                   std::to_address(digits.end()),
                                                   channel);
        if(error == std::errc{} && stop == std::to_address(digits.end())) { ++tail.rows[channel]; }
    }
    tail.cut = rest.size();
    if(!rest.empty()) {
        std::error_code error;
        std::filesystem::resize_file(file, size + text.size() - rest.size(), error);
        if(error) { tail.cut = 0; }
    }
    return tail;
}

}   // namespace uc_log::printer::rttlog
