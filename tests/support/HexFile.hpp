#pragma once

// An Intel HEX file for a test, in the temporary directory, removed with the object: the records a build's objcopy
// writes - an extended linear address record (04) wherever the upper 16 bits of the address change, data records (00)
// of at most 16 bytes, the end (01).
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace uc_log::test {

struct HexPiece {
    std::uint32_t          address{};
    std::vector<std::byte> data{};
};

/// `count` bytes counting on from `from` (wrapping at 256).
inline std::vector<std::byte> countingBytes(std::size_t  count,
                                            std::uint8_t from) {
    std::vector<std::byte> bytes(count);
    for(std::size_t i = 0; i != count; ++i) {
        bytes[i] = static_cast<std::byte>(static_cast<std::uint8_t>(from + i));
    }
    return bytes;
}

/// The text of a hex file of `pieces`.
inline std::string hexText(std::initializer_list<HexPiece> pieces) {
    std::string                  text;
    std::optional<std::uint32_t> upper{};
    auto const                   record
      = [&](std::uint8_t type, std::uint16_t offset, std::span<std::byte const> data) {
            unsigned sum = static_cast<unsigned>(data.size()) + (unsigned{offset} >> 8U)
                         + (unsigned{offset} & 0xFFU) + unsigned{type};
            text += fmt::format(":{:02X}{:04X}{:02X}", data.size(), offset, type);
            for(auto const b : data) {
                sum += std::to_integer<unsigned>(b);
                text += fmt::format("{:02X}", std::to_integer<unsigned>(b));
            }
            text += fmt::format("{:02X}\n", (0x100U - (sum & 0xFFU)) & 0xFFU);
        };
    for(auto const& piece : pieces) {
        for(std::size_t done = 0; done != piece.data.size();) {
            auto const address = piece.address + static_cast<std::uint32_t>(done);
            if(upper != address >> 16U) {
                upper = address >> 16U;
                std::array<std::byte, 2> const high{static_cast<std::byte>(*upper >> 8U),
                                                    static_cast<std::byte>(*upper & 0xFFU)};
                record(4, 0, high);
            }
            // a record stays inside its 64 KiB
            auto const n = std::min({std::size_t{16},
                                     piece.data.size() - done,
                                     std::size_t{0x1'0000U - (address & 0xFFFFU)}});
            record(0,
                   static_cast<std::uint16_t>(address & 0xFFFFU),
                   std::span{piece.data}.subspan(done, n));
            done += n;
        }
    }
    record(1, 0, {});
    return text;
}

class HexFile {
public:
    /// A file named for `name` and this process, holding `text`.
    HexFile(std::string_view name,
            std::string_view text)
      : path_{std::filesystem::temp_directory_path()
              / fmt::format("uc_log_{}_{}.hex",
                            name,
                            ::getpid())} {
        std::ofstream{path_} << text;
    }

    HexFile(std::string_view                name,
            std::initializer_list<HexPiece> pieces)
      : HexFile{name,
                hexText(pieces)} {}

    ~HexFile() {
        std::error_code ec;
        std::filesystem::remove(path_, ec);
    }

    HexFile(HexFile const&)            = delete;
    HexFile& operator=(HexFile const&) = delete;

    [[nodiscard]] std::string path() const { return path_.string(); }

private:
    std::filesystem::path path_;
};

}   // namespace uc_log::test
