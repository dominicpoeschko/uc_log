#pragma once

// Which image the target runs now - not which one its flash holds. Two signs, and neither needs a read of the flash:
//
// - The vector table the core uses (VTOR). The core's reset clears it, a Kvasir image writes its own table's address there
//   at every start (core_cortex_common CleanCore.hpp), and an image that lives in RAM, a loader in front of the build or
//   a build of another layout has its table somewhere else. An image may move its table into RAM (Kvasir_SDK
//   StartUp/RamVectorTable.hpp): a copy, told by its first two words. Two builds with their tables at the same address
//   are not told apart by it.
// - The build id the image leaves in its boot words at every start (detail/BuildId.hpp). RAM keeps it, so alone it also
//   names an image that ran before the one that runs now and has no uc_log.
//
// The firmware check, the loss ledger's watch and the wait behind a reset ask here.

#include "uc_log/detail/BuildId.hpp"
#include "uc_log/detail/RttEpoch.hpp"
#include "uc_log/printer/CortexM.hpp"
#include "uc_log/printer/HexImage.hpp"
#include "uc_log/printer/Le32.hpp"
#include "uc_log/printer/MapSymbols.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>

namespace uc_log::printer {

/// The linker symbol at the vector table's start (Kvasir_SDK linker/common_vectors_body.inc.ld);
/// the SDK's J-Link script takes the table from it too (cmake/tools/ram_image_jlink.py).
inline constexpr std::string_view vectorTableSymbol{"_LINKER_vectors_start_"};
/// Around the table of the second core, which an image that starts one gives it (Kvasir_SDK
/// linker/common_text_body.inc.ld); one address where it has none.
inline constexpr std::string_view core1VectorsStartSymbol{"_LINKER_INTERN_core1_vectors_start_"};
inline constexpr std::string_view core1VectorsEndSymbol{"_LINKER_INTERN_core1_vectors_end_"};

using BuildId = std::array<std::byte, uc_log::Detail::buildIdBytes>;

/// Where an image keeps its build id (detail/BuildId.hpp), from the map: the boot words with the copy, the note.
struct BuildIdPlace {
    std::uint32_t bootWords;
    std::uint32_t note;
};

/// Where the vector tables of an image are, from the map.
struct VectorTables {
    std::uint32_t boot;   // the boot core's
    /// The second core's lies in [core1Begin, core1End) (behind its alignment); none: both 0.
    std::uint32_t core1Begin{};
    std::uint32_t core1End{};
};

/// Where a build tells the printer whether it runs, from its map.
struct ImagePlaces {
    std::optional<BuildIdPlace> buildId{};
    std::optional<VectorTables> vectors{};   // nullopt: a map without the symbol
};

inline std::optional<VectorTables> vectorTablesOf(MapSymbols const& map) {
    auto const boot = map.value(vectorTableSymbol);
    if(!boot) { return std::nullopt; }
    auto const begin = map.value(core1VectorsStartSymbol).value_or(0);
    auto const end   = map.value(core1VectorsEndSymbol).value_or(0);
    return begin < end ? VectorTables{.boot = *boot, .core1Begin = begin, .core1End = end}
                       : VectorTables{.boot = *boot};
}

/// Whose vector table the core uses.
enum class TableInUse : std::uint8_t {
    ours,      // the build's
    inRam,     // one in RAM: the build's own copy or another image's
    another,   // not the build's
    none,      // none since the core's reset: a boot ROM runs, or nothing
    unknown    // not read, or the map does not say where the build's is
};

/// From VTOR as read (nullopt: it was not). A build whose table is at address 0 reads as `ours` out of the reset too.
constexpr TableInUse tableInUse(std::optional<std::uint32_t> const& vtor,
                                std::optional<VectorTables> const&  tables) {
    if(!vtor || !tables) { return TableInUse::unknown; }
    if(*vtor == tables->boot || (*vtor >= tables->core1Begin && *vtor < tables->core1End)) {
        return TableInUse::ours;
    }
    if(*vtor == cortex_m::vtorAtReset) { return TableInUse::none; }
    if(*vtor >= cortex_m::sramBegin && *vtor < cortex_m::sramEnd) { return TableInUse::inRam; }
    return TableInUse::another;
}

/// `size` bytes of the image from `address` on, in its segments; nullopt: the hex file does not hold them in one piece.
inline std::optional<std::span<std::byte const>> imageBytes(std::span<HexSegment const> image,
                                                            std::uint32_t               address,
                                                            std::uint32_t               size) {
    for(auto const& s : image) {
        if(address >= s.address
           && std::uint64_t{address} + size <= s.address + std::uint64_t{s.data.size()})
        {
            return std::span{s.data}.subspan(address - s.address, size);
        }
    }
    return std::nullopt;
}

/// The bytes of the build-id note the hex file holds at `note`, up to the hash's first 8 (in the image's segments);
/// nullopt: no note there.
inline std::optional<std::span<std::byte const>> buildIdNoteOf(std::span<HexSegment const> image,
                                                               std::uint32_t               note) {
    auto const at
      = imageBytes(image, note, uc_log::Detail::buildIdHashAt + uc_log::Detail::buildIdBytes);
    if(!at
       || !uc_log::Detail::isBuildIdNote(le32(*at, 0), le32(*at, 4), le32(*at, 8), le32(*at, 12)))
    {
        return std::nullopt;
    }
    return at;
}

/// The 8 bytes of the build id the hex file's note holds; nullopt: no build-id note there.
inline std::optional<BuildId> buildIdOf(std::span<HexSegment const> image,
                                        std::uint32_t               note) {
    auto const at = buildIdNoteOf(image, note);
    if(!at) { return std::nullopt; }
    BuildId id{};
    std::ranges::copy(at->subspan(uc_log::Detail::buildIdHashAt), id.begin());
    return id;
}

/// The boot words up to the build id's copy (detail/RttEpoch.hpp), which buildIdIn takes.
inline constexpr std::uint32_t bootWordsBytes
  = uc_log::Detail::buildIdWordsOffset + uc_log::Detail::buildIdBytes;

/// The build id in the boot words `words` as read from the target; nullopt: too few bytes, or the epoch is odd - a boot
/// in its init. The copy counts only XOR the epoch it was written for (detail/BuildId.hpp): one an earlier boot or another
/// image left gives an id no build has.
inline std::optional<BuildId> buildIdIn(std::span<std::byte const> words) {
    if(words.size() < bootWordsBytes) { return std::nullopt; }
    if(!uc_log::Detail::epochBlockIsReady(le32(words))) { return std::nullopt; }
    BuildId id{};
    for(std::size_t i = 0; i != id.size(); ++i) {
        id[i] = words[uc_log::Detail::buildIdWordsOffset + i] ^ words[i % 4];
    }
    return id;
}

/// Whether what is read at the build's own RAM addresses is the build's, by VTOR and the boot words read with it.
/// `expected`: the hex file's build id. A sign the map or the hex file does not give says nothing against it.
inline bool runsBuild(ImagePlaces const&                  places,
                      std::optional<BuildId> const&       expected,
                      std::optional<std::uint32_t> const& vtor,
                      std::span<std::byte const>          bootWords) {
    auto const table = tableInUse(vtor, places.vectors);
    if(table == TableInUse::another || table == TableInUse::none) { return false; }
    return !places.buildId || !expected || buildIdIn(bootWords) == expected;
}

/// The build id of a hex file, parsed once per change of the file (a rebuild under a running printer). From one thread.
class HexBuildId {
public:
    explicit HexBuildId(std::filesystem::path file) : file_{std::move(file)} {}

    /// `note`: the note's address, from the map of the same build. nullopt: no hex file, or no note there.
    std::optional<BuildId> get(std::uint32_t note) {
        std::error_code ec;
        auto const      time = std::filesystem::last_write_time(file_, ec);
        if(ec) { return std::nullopt; }
        if(time != time_ || note != note_) {
            std::ifstream in{file_};
            auto const    image = parseIntelHex(in);
            id_                 = image ? buildIdOf(*image, note) : std::nullopt;
            time_               = time;
            note_               = note;
        }
        return id_;
    }

    /// Whether the file was written before `map`, a map's write time: a rebuild has linked and not made its hex file yet,
    /// the note is the build's before.
    [[nodiscard]] bool olderThan(std::filesystem::file_time_type map) const {
        std::error_code ec;
        auto const      time = std::filesystem::last_write_time(file_, ec);
        return !ec && time < map;
    }

private:
    std::filesystem::path                          file_;
    std::optional<std::filesystem::file_time_type> time_;
    std::optional<std::uint32_t>                   note_;
    std::optional<BuildId>                         id_;
};

}   // namespace uc_log::printer
