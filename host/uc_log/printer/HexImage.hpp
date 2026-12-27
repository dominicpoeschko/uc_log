#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <istream>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <vector>

/// An Intel HEX image, to check that the board runs the build the log is decoded with.
namespace uc_log::printer {

struct HexSegment {
    std::uint32_t          address{};
    std::vector<std::byte> data{};
};

/// zlib's CRC-32, the same as Python's zlib.crc32.
constexpr std::uint32_t crc32(std::span<std::byte const> data,
                              std::uint32_t              crc = 0) {
    static constexpr auto table = [] {
        std::array<std::uint32_t, 256> t{};
        for(std::uint32_t i = 0; i != 256; ++i) {
            std::uint32_t c = i;
            for(int k = 0; k != 8; ++k) { c = (c & 1U) != 0 ? 0xEDB88320U ^ (c >> 1U) : c >> 1U; }
            t[i] = c;
        }
        return t;
    }();
    crc = ~crc;
    for(auto const b : data) {
        crc = table[(crc ^ std::to_integer<std::uint32_t>(b)) & 0xFFU] ^ (crc >> 8U);
    }
    return ~crc;
}

/// Contiguous records become one segment; start address records (03, 05) are skipped.
inline std::expected<std::vector<HexSegment>,
                     std::string>
parseIntelHex(std::istream& in) {
    std::vector<HexSegment> segments;
    std::uint32_t           base = 0;
    std::string             line;
    std::size_t             lineNumber = 0;
    auto const              fail       = [&](std::string_view why) {
        return std::unexpected{"hex file line " + std::to_string(lineNumber) + ": "
                               + std::string{why}};
    };
    while(std::getline(in, line)) {
        ++lineNumber;
        while(!line.empty() && (line.back() == '\r' || line.back() == ' ')) { line.pop_back(); }
        if(line.empty()) { continue; }
        if(line.front() != ':' || line.size() < 11 || line.size() % 2 == 0) {
            return fail("not a record");
        }
        std::vector<std::uint8_t> bytes((line.size() - 1) / 2);
        for(std::size_t i = 0; i != bytes.size(); ++i) {
            auto const pair = std::string_view{line}.substr(1 + i * 2, 2);
            if(std::from_chars(pair.begin(), pair.end(), bytes[i], 16).ptr != pair.end()) {
                return fail("not hex");
            }
        }
        std::uint8_t sum = 0;
        for(auto const b : bytes) { sum = static_cast<std::uint8_t>(sum + b); }
        if(sum != 0) { return fail("checksum"); }
        std::size_t const count = bytes[0];
        if(bytes.size() != count + 5) { return fail("length"); }
        std::uint32_t const offset = (std::uint32_t{bytes[1]} << 8U) | bytes[2];
        auto const          type   = bytes[3];
        if(type == 1) { break; }
        if(type == 2 && count == 2) {
            base = ((std::uint32_t{bytes[4]} << 8U) | bytes[5]) << 4U;
        } else if(type == 4 && count == 2) {
            base = ((std::uint32_t{bytes[4]} << 8U) | bytes[5]) << 16U;
        } else if(type == 0) {
            std::uint32_t const address = base + offset;
            if(segments.empty() || segments.back().address + segments.back().data.size() != address)
            {
                segments.push_back({address, {}});
            }
            for(std::size_t i = 0; i != count; ++i) {
                segments.back().data.push_back(static_cast<std::byte>(bytes[4 + i]));
            }
        }
    }
    return segments;
}

inline std::uint32_t imageCrc(std::span<HexSegment const> segments) {
    std::uint32_t crc = 0;
    for(auto const& s : segments) { crc = crc32(s.data, crc); }
    return crc;
}

struct ImageCheck {
    /// `left`: CompareOptions::leave ended the compare before it knew
    enum class Result { match, different, unreadable, left };

    Result        result{Result::unreadable};
    std::uint32_t firstDifference{};   // an address, for Result::different
    std::size_t   comparedBytes{};
    std::string   error{};
};

struct CompareOptions {
    /// the chunk that holds this address is compared first: where an image says which build it is (its build-id note)
    std::optional<std::uint32_t> firstAt{};
    /// asked before every read: true leaves the compare (Result::left) - something waits that its answer is not worth
    std::function<bool()> leave{};
};

/// Only below the Cortex-M SRAM base: RAM changes as soon as the firmware runs. Most targets that run another image
/// are known by one of the first three reads: the chunk of CompareOptions::firstAt (another build), the image's last
/// one (a flashing cut part way that wrote from the start leaves the old end), its first one (a flashing that writes
/// its first sector last leaves that blank; a smaller image flashed over this one leaves this one's whole end). Then the
/// rest from the end. The order matters where a read is slow: a small image over a big one left 340 KiB that matched
/// behind it, 2-8 s through a probe. firstDifference is the first differing byte of the first chunk found to differ.
template<typename ReadF>
ImageCheck compareImage(std::span<HexSegment const> segments,
                        ReadF&&                     read,
                        CompareOptions const&       options = {}) {
    static constexpr std::uint32_t sramBase = 0x2000'0000U;
    static constexpr std::size_t   chunk    = 4096;

    struct Chunk {
        std::uint32_t              address;
        std::span<std::byte const> data;
    };

    std::vector<Chunk> chunks;
    for(auto const& s : segments) {
        if(s.address >= sramBase) { continue; }
        for(std::size_t at = 0; at < s.data.size(); at += chunk) {
            chunks.push_back({s.address + static_cast<std::uint32_t>(at),
                              std::span{s.data}.subspan(at, std::min(chunk, s.data.size() - at))});
        }
    }
    std::ranges::reverse(chunks);
    if(chunks.size() > 2) { std::rotate(chunks.begin() + 1, chunks.end() - 1, chunks.end()); }
    if(options.firstAt) {
        auto const first = std::ranges::find_if(chunks, [&](Chunk const& c) {
            return *options.firstAt >= c.address && *options.firstAt < c.address + c.data.size();
        });
        if(first != chunks.end()) { std::rotate(chunks.begin(), first, first + 1); }
    }
    ImageCheck             check{};
    std::vector<std::byte> buffer(chunk);
    for(auto const& c : chunks) {
        if(options.leave && options.leave()) {
            check.result = ImageCheck::Result::left;
            return check;
        }
        auto const out = std::span{buffer}.first(c.data.size());
        if(!read(c.address, out)) {
            // a read that waited for the flash and was left is no unreadable target
            check.result = options.leave && options.leave() ? ImageCheck::Result::left
                                                            : ImageCheck::Result::unreadable;
            if(check.result == ImageCheck::Result::unreadable) {
                check.error = "cannot read target memory";
            }
            return check;
        }
        if(auto const differs = std::ranges::mismatch(out, c.data); differs.in1 != out.end()) {
            check.result = ImageCheck::Result::different;
            check.firstDifference
              = c.address + static_cast<std::uint32_t>(differs.in1 - out.begin());
            return check;
        }
        check.comparedBytes += c.data.size();
    }
    check.result
      = check.comparedBytes != 0 ? ImageCheck::Result::match : ImageCheck::Result::unreadable;
    if(check.comparedBytes == 0) { check.error = "the image has nothing below the SRAM"; }
    return check;
}

/// The firmware check of a chip whose flash sits behind a cache: `flash` compares through the uncached alias
/// (address + uncachedOffset), the verdict on what is in the flash; `cached` compares the view the cores fetch from,
/// only when the flash matches and there is an alias (uncachedOffset != 0) - a difference there is a cache line that
/// is not what the flash holds.
struct FlashCheck {
    ImageCheck flash{};
    ImageCheck cached{};

    [[nodiscard]] bool cacheDiffers() const {
        return flash.result == ImageCheck::Result::match
            && cached.result == ImageCheck::Result::different;
    }

    /// CompareOptions::leave ended one of the two compares: nothing is known
    [[nodiscard]] bool left() const {
        return flash.result == ImageCheck::Result::left
            || cached.result == ImageCheck::Result::left;
    }
};

template<typename ReadF>
FlashCheck checkFlash(std::span<HexSegment const> segments,
                      ReadF&&                     read,
                      std::uint32_t               uncachedOffset,
                      CompareOptions const&       options = {}) {
    FlashCheck check{};
    check.flash = compareImage(
      segments,
      [&](std::uint32_t address, std::span<std::byte> out) {
          return read(address + uncachedOffset, out);
      },
      options);
    if(check.flash.result == ImageCheck::Result::match && uncachedOffset != 0) {
        check.cached = compareImage(segments, read, options);
    }
    return check;
}
}   // namespace uc_log::printer
