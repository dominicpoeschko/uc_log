#pragma once
// What a transport that keeps the log of a killed printer (a Kvasir debug probe's, uc_log/probe/Replay.hpp) needs of the
// reader to write that log's lines: the reader's sink and its way to load a string catalog. Nothing of a probe.

#include "remote_fmt/parser.hpp"
#include "remote_fmt/wire.hpp"
#include "uc_log/printer/BootLedger.hpp"
#include "uc_log/printer/RttSource.hpp"
#include "uc_log/printer/WrittenLog.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace uc_log::printer {

/// What decodes a log's frames.
struct LogStrings {
    std::unordered_map<std::uint16_t, std::string> strings{};
    remote_fmt::FrameCheck                         frameCheck{remote_fmt::FrameCheck::either};
};

/// The log a place in a probe's stream stands in, of another image than the build's: how it is decoded.
struct OtherImage {
    std::vector<std::uint32_t> logRings{};   // the up rings that carry log records
    std::optional<std::filesystem::path>
      strings{};   // a copy of its catalog; nullopt: there is none
};

struct KilledLog {
    /// A line of the log channel `channel`, decoded (ReaderSink::entry).
    std::function<void(std::size_t, std::string_view, std::optional<remote_fmt::catalog_id>)> entry;
    /// Every line given until now out of the merge and in the log file (ReaderSink::writeAll).
    std::function<std::optional<WrittenLog>()> writeAll;
    /// The catalog in that file, the lines' until the next one is loaded; nullopt: it cannot be read.
    std::function<std::optional<LogStrings>(std::filesystem::path const&)> strings;
    /// What the decoder found wrong in the stream, or in a line's format.
    std::function<void(std::string_view, remote_fmt::ParseError)> wrong;
    /// The first bytes of a boot: the boot read before it, its RTT epoch and the count's words as its session began
    /// (reader/BootCount.hpp says the boots between them); empty: they are not counted.
    std::function<void(BootLedger::ReadBoot const&, std::uint32_t, SessionBoots const&)> bootRead{};
    std::function<void(std::string_view)>                                                say;
    std::function<void(std::string_view)>                                                sayError;
};

}   // namespace uc_log::printer
