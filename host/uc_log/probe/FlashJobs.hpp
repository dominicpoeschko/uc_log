#pragma once
// What uc_log_probe_tool does with a target's flash beside writing an image into it (ProbeTool.hpp): an image compared
// with what the flash holds, a range of the flash erased, memory written into a file on this PC. The first two run on a
// flashing the tool has begun (Wire.hpp, FlashBegin to FlashEnd); the target starts again behind each.
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/HexImage.hpp"
#include "uc_log/probe/Client.hpp"
#include "uc_log/probe/HostWire.hpp"
#include "uc_log/probe/ProbeFlash.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <fmt/format.h>
#include <fstream>
#include <ios>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace uc_log::probe {

/// `bytes` bytes from `address` on.
struct MemoryRange {
    std::uint32_t address{};
    std::uint32_t bytes{};

    [[nodiscard]] constexpr std::uint64_t end() const { return std::uint64_t{address} + bytes; }

    bool operator==(MemoryRange const&) const = default;
};

namespace Detail {
    inline std::chrono::milliseconds patienceOf(HostWire::FlashBegun const& begun) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(begun.patience);
    }
}   // namespace Detail

/// The flashing `begun` ended: FlashEnd, asked again while a call of the chip still runs, for the probe's patience at
/// most. The target runs behind it.
inline void endFlashing(Client&                     client,
                        HostWire::FlashBegun const& begun) {
    using Clock         = uc_log::printer::Clock;
    auto const patience = Detail::patienceOf(begun);
    auto const asked    = Clock::now();
    while(client.call(HostWire::FlashEnd{.halt = false}, patience).pending) {
        if(Clock::now() - asked >= patience) {
            throw std::runtime_error{
              fmt::format("the probe did not end the flashing within {} ms", patience.count())};
        }
        Clock::sleep_for(FlashRun::endPause);
    }
}

// ---- an image compared with the flash
/// How the flash and an image differ, sector by sector. A flashing of the image writes the sectors that differ and
/// with them always the image's first one (ProbeFlash.hpp).
struct FlashCompared {
    std::uint32_t sectors{};   // the sectors the image touches
    /// of them the ones that differ: 0, the flash holds the image. Where only the SHA-256 of a unit tells (a CRC-32
    /// that collides), all of that unit's
    std::uint32_t differing{};
    std::uint32_t first{};   // the first of those
    std::uint64_t end{};     // and where the last one ends

    bool operator==(FlashCompared const&) const = default;
};

namespace Detail {
    inline FlashCompared compareSectors(Client&                                      client,
                                        HostWire::FlashBegun const&                  begun,
                                        std::span<uc_log::printer::HexSegment const> image) {
        auto const patience = patienceOf(begun);
        auto const laid
          = sectorsOf(image, FlashGeometry{.base = begun.base, .sector = begun.sector});
        if(!laid) { throw std::runtime_error{laid.error()}; }
        auto const units = unitsOf(*laid, begun);
        if(!units) { throw std::runtime_error{units.error()}; }

        FlashCompared compared{.sectors = static_cast<std::uint32_t>(laid->size())};
        auto const    differ = [&](FlashUnit const& unit, std::uint16_t which) {
            if(which == 0) { return; }
            auto const first
              = unit.address + (static_cast<std::uint32_t>(std::countr_zero(which)) * begun.sector);
            if(compared.differing == 0) { compared.first = first; }
            compared.differing += static_cast<std::uint32_t>(std::popcount(which));
            compared.end = std::uint64_t{unit.address}
                         + (static_cast<std::uint64_t>(std::bit_width(which)) * begun.sector);
        };
        auto const each = [&](FlashUnit const& unit, auto&& take) {
            for(unsigned n = 0; n != Limit::unitSectors; ++n) {
                if(((std::uint32_t{unit.present} >> n) & 1U) != 0) {
                    take(laid->at(unit.address + (n * begun.sector)));
                }
            }
        };

        for(auto const& unit : *units) {
            HostWire::FlashPlan plan{.address = unit.address, .present = unit.present, .crcs = {}};
            each(unit, [&](std::span<std::byte const> bytes) {
                plan.crcs.push_back(uc_log::printer::crc32(bytes));
            });
            differ(unit, client.call(plan, patience).wanted);
        }
        // A FlashVerify ends the planning, and the probe erases what a plan wanted from there on: it is asked only
        // where no plan wanted anything. The CRC-32 of every sector matched then; this is the SHA-256 on top.
        if(compared.differing != 0) { return compared; }
        static_assert(!flashFirstSectorAlways,
                      "the end of the planning alone would erase the image's first sector");
        auto const verify = [&](FlashUnit const& unit) {
            if(unit.present == 0) { return; }
            std::vector<std::byte> bytes;
            each(unit, [&](std::span<std::byte const> sector) {
                bytes.insert(bytes.end(), sector.begin(), sector.end());
            });
            try {
                client.call(HostWire::FlashVerify{.address = unit.address,
                                                  .present = unit.present,
                                                  .sha256  = sha256Of(bytes)},
                            patience);
            } catch(Refused const& e) {
                if(e.why != Failure::flash) { throw; }
                differ(unit, unit.present);
            }
        };
        // the image's first sector on its own, the last one (Wire.hpp FlashVerify)
        auto const firstBit
          = static_cast<std::uint16_t>(1U << std::countr_zero(units->front().present));
        for(auto unit : *units) {
            if(unit.address == units->front().address) {
                unit.present = static_cast<std::uint16_t>(unit.present & ~firstBit);
            }
            verify(unit);
        }
        // refused (badRequest) while a unit is not verified: known by then
        if(compared.differing == 0) {
            verify(FlashUnit{.address = units->front().address, .present = firstBit});
        }
        return compared;
    }
}   // namespace Detail

/// `image` against the flash, sector by sector as a flashing would lay it: a byte of a touched sector the image does
/// not cover is 0xFF. Nothing is erased or written. Ends the flashing `begun`; the target runs. An error: what the
/// probe refused, or an image that does not lie in the flash. Throws LinkError when the connection is gone (the probe
/// ends the flashing itself then).
inline std::expected<FlashCompared,
                     std::string>
compareFlash(Client&                                      client,
             HostWire::FlashBegun const&                  begun,
             std::span<uc_log::printer::HexSegment const> image) {
    auto const compared = [&]() -> std::expected<FlashCompared, std::string> {
        try {
            return Detail::compareSectors(client, begun, image);
        } catch(LinkError const&) { throw; } catch(std::exception const& e) {
            return std::unexpected{std::string{e.what()}};
        }
    }();
    endFlashing(client, begun);
    return compared;
}

// ---- a range erased
/// What an erase of `asked` covers: whole sectors of the flash; nullopt: all of the flash, where the probe knows its
/// size by its row of the part - a size it only proved is that much at least. An error, before anything is erased, says
/// what is wrong.
inline std::expected<MemoryRange,
                     std::string>
eraseRange(HostWire::FlashBegun const&       begun,
           std::optional<MemoryRange> const& asked) {
    bool const known = begun.size != 0 && begun.sizeFrom == FlashSizeFrom::row;
    if(!asked) {
        if(known) { return MemoryRange{.address = begun.base, .bytes = begun.size}; }
        return std::unexpected{
          fmt::format("the size of the flash part {:02x} {:02x} {:02x} is not known: name the "
                      "range, ADDRESS and BYTES",
                      begun.jedec[0],
                      begun.jedec[1],
                      begun.jedec[2])};
    }
    std::uint64_t const sector = begun.sector;
    if(sector == 0) { return std::unexpected{std::string{"the probe names no sector size"}}; }
    if(asked->address < begun.base) {
        return std::unexpected{fmt::format("{:#010x} is below the target's flash (from {:#010x})",
                                           asked->address,
                                           begun.base)};
    }
    std::uint64_t const offset = asked->address - begun.base;
    if(offset % sector != 0 || asked->bytes % sector != 0) {
        auto const first = begun.base + ((offset / sector) * sector);
        auto const end   = begun.base + (((offset + asked->bytes + sector - 1) / sector) * sector);
        return std::unexpected{
          fmt::format("{:#010x} to {:#010x} is not whole sectors of {} bytes - the sectors it "
                      "touches are {:#010x} {:#x}",
                      asked->address,
                      asked->end(),
                      sector,
                      first,
                      end - first)};
    }
    if(known && asked->end() > std::uint64_t{begun.base} + begun.size) {
        return std::unexpected{fmt::format("{:#010x} is beyond the flash's {} bytes from {:#010x}",
                                           asked->end(),
                                           begun.size,
                                           begun.base)};
    }
    return *asked;
}

/// `range` (eraseRange) erased and proven blank: a flashing of 0xFF, which writes only the sectors that hold something
/// else and ends with the target's SHA-256 of every one. Ends the flashing `begun`; the target is halted at its reset
/// vector.
inline FlashOutcome eraseFlash(Client&                     client,
                               HostWire::FlashBegun const& begun,
                               MemoryRange const&          range) {
    std::array const blank{
      uc_log::printer::HexSegment{.address = range.address,
                                  .data    = std::vector<std::byte>(range.bytes, std::byte{0xFF})}
    };
    return FlashRun{client, begun}.run(blank);
}

// ---- memory into a file
/// Where a dump of `range` is read. A flashing's addresses are the flash's own; what a core sees there is a translation
/// of them (an image in one slot of an A/B pair stands at the beginning of the flash's window while it runs) and can be
/// an old line of the cache. An RP2350's flash window is therefore read through its untranslated one, 0x0C000000 above
/// (RP2350 datasheet 4.4, 0x1c: "Uncached, untranslated XIP access - bypass QMI address translation"; one 16 MB window
/// for each of the two chip selects); every other address is read as it is.
constexpr std::uint32_t dumpReadsAt(Chip               chip,
                                    MemoryRange const& range) {
    constexpr std::uint32_t window{0x1000'0000U};
    constexpr std::uint32_t windowEnd{0x1200'0000U};
    constexpr std::uint32_t untranslated{0x1C00'0000U};
    if(chip == Chip::rp2350 && range.address >= window && range.end() <= windowEnd) {
        return range.address - window + untranslated;
    }
    return range.address;
}

enum class DumpForm : std::uint8_t { bin, hex };

/// The form a dump's file name asks for; nullopt: neither .bin nor .hex.
constexpr std::optional<DumpForm> dumpFormOf(std::string_view file) {
    if(file.ends_with(".bin")) { return DumpForm::bin; }
    if(file.ends_with(".hex")) { return DumpForm::hex; }
    return std::nullopt;
}

/// `bytes`, from `address` on, as an Intel HEX file: an extended linear address record (04) wherever the upper 16 bits
/// of the address change, data records (00) of at most 16 bytes, the end (01).
inline std::string intelHex(std::uint32_t              address,
                            std::span<std::byte const> bytes) {
    static constexpr std::size_t recordMost{16};
    static constexpr std::size_t bankBytes{0x1'0000};
    std::string                  text;
    auto const                   record
      = [&](std::uint8_t type, std::uint32_t offset, std::span<std::byte const> data) {
            auto sum = static_cast<unsigned>(data.size()) + (offset >> 8U) + (offset & 0xFFU)
                     + unsigned{type};
            text += fmt::format(":{:02X}{:04X}{:02X}", data.size(), offset, type);
            for(auto const b : data) {
                sum += std::to_integer<unsigned>(b);
                text += fmt::format("{:02X}", std::to_integer<unsigned>(b));
            }
            text += fmt::format("{:02X}\n", (0x100U - (sum & 0xFFU)) & 0xFFU);
        };
    std::optional<std::uint32_t> bank{};
    for(std::size_t done = 0; done != bytes.size();) {
        auto const at = address + static_cast<std::uint32_t>(done);
        if(bank != at >> 16U) {
            bank = at >> 16U;
            record(4,
                   0,
                   std::array{static_cast<std::byte>(*bank >> 8U),
                              static_cast<std::byte>(*bank & 0xFFU)});
        }
        auto const offset = at & 0xFFFFU;
        auto const n      = std::min({recordMost, bytes.size() - done, bankBytes - offset});
        record(0, offset, bytes.subspan(done, n));
        done += n;
    }
    record(1, 0, {});
    return text;
}

/// `bytes`, read from `address` on, into `file`, in the form its name asks for. An error: the file was not written
/// whole.
inline std::expected<void,
                     std::string>
writeDump(std::string const&         file,
          std::uint32_t              address,
          std::span<std::byte const> bytes) {
    std::string text;
    if(dumpFormOf(file) == DumpForm::hex) {
        text = intelHex(address, bytes);
    } else {
        text.resize(bytes.size());
        std::ranges::transform(bytes, text.begin(), [](std::byte b) {
            return std::to_integer<char>(b);
        });
    }
    std::ofstream out{file, std::ios::binary | std::ios::trunc};
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.close();
    if(!out) { return std::unexpected{fmt::format("cannot write {:?}", file)}; }
    return {};
}

}   // namespace uc_log::probe
