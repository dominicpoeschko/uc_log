// printer/MapFacts.hpp: the RTT control block from the three map shapes (its address, and its buffer count from its
// size), the other facts from one read, and a map that changes on disk read again; printer/MapImage.hpp: the reader's
// questions about the image answered from them.
#include "support/Check.hpp"
#include "uc_log/printer/MapFacts.hpp"
#include "uc_log/printer/MapImage.hpp"
#include "uc_log/printer/RttReader.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <unistd.h>

namespace {

bool blockIs(std::string const& map,
             std::uint32_t      address,
             std::uint32_t      buffers) {
    std::istringstream in{map};
    auto const b = uc_log::printer::rttBlockOf(uc_log::printer::MapSymbols::parse(in), "x.map");
    return b && b->address == address && b->totalBuffers == buffers;
}

void shapes() {
    // lld: vma, lma, size, align on the symbol line; 24 + 3 * 24 bytes = 3 buffers
    CHECK(
      blockIs(
        "20000100 20000100       60     4         x.o:(.bss._ZN6uc_log6Detail15rttControlBlockE)\n"
        "20000100 20000100       60     1                 uc_log::Detail::rttControlBlock\n",
        0x2000'0100U,
        3),
      "lld map");
    // GNU ld: the size on the input-section line before, the symbol line with the same address
    CHECK(blockIs(" .bss._ZN6uc_log6Detail15rttControlBlockE\n"
                  "                0x20000200       0x48 main.o\n"
                  "                0x20000200                uc_log::Detail::rttControlBlock\n",
                  0x2000'0200U,
                  2),
          "GNU ld map");
    // GNU ld, the block in a section of another name: address and size on that section's line, the symbol line after
    CHECK(blockIs(" .bss.rtt\n"
                  "                0x20000280       0x60 main.o\n"
                  "                0x20000280                uc_log::Detail::rttControlBlock\n",
                  0x2000'0280U,
                  3),
          "GNU ld map, size from the section line before the symbol");
    // GNU ld with LTO: the symbol localised, only the input-section line (numbers on it or on the next one)
    CHECK(blockIs(
            " .bss._ZN6uc_log6Detail15rttControlBlockE 0x20000300 0x30 /tmp/cc.ltrans0.ltrans.o\n",
            0x2000'0300U,
            1),
          "GNU ld with LTO, one line");
    CHECK(blockIs(" .bss._ZN6uc_log6Detail15rttControlBlockE\n                0x20000310       "
                  "0x30 /tmp/cc.ltrans0.o\n",
                  0x2000'0310U,
                  1),
          "GNU ld with LTO, numbers on the next line");
    std::istringstream other{"20000100 20000100       10     1                 something_else\n"};
    auto const         none
      = uc_log::printer::rttBlockOf(uc_log::printer::MapSymbols::parse(other), "x.map");
    CHECK(none && none->none && none->address == 0,
          "a map naming no control block: an image without RTT, not an error");
    std::istringstream empty{""};
    CHECK(!uc_log::printer::rttBlockOf(uc_log::printer::MapSymbols::parse(empty), "x.map"),
          "a map without symbols: said");
    std::istringstream odd{
      "20000100 20000100       61     1                 uc_log::Detail::rttControlBlock\n"};
    CHECK(!uc_log::printer::rttBlockOf(uc_log::printer::MapSymbols::parse(odd), "x.map"),
          "a candidate of no plausible size: said, not taken for no RTT");
    CHECK(
      !blockIs("20000100 20000100       61     1                 uc_log::Detail::rttControlBlock\n",
               0x2000'0100U,
               3),
      "a size that is no header plus whole descriptors is not taken");
}

void cachedAndReread() {
    auto const file
      = std::filesystem::temp_directory_path() / fmt::format("map_facts_{}.map", ::getpid());
    {
        std::ofstream out{file};
        out
          << "20000100 20000100       30     1                 uc_log::Detail::rttControlBlock\n"
             "20002cfc 20002cfc       10     1                 kvasir_announced_reset\n"
             "20000000 20000000        8     4                 uc_log_boot_words\n"
             "20079780 20079780       30     1                 uc_log::Detail::LossMembers<B, L, "
             "2u>::lossLedger\n"
             // the build id's note (detail/BuildId.hpp), a linker-script name; its copy is in the boot words
             "10005968 10005968        0     1         _LINKER_build_id_ = .\n"
             // the vector tables, linker-script names too: the boot core's, the range around the second core's
             "10000000 10000000        0     1         _LINKER_vectors_start_ = .\n"
             "10000128 10000128        0     1         _LINKER_INTERN_core1_vectors_start_ = .\n"
             "100002d0 100002d0        0     1         _LINKER_INTERN_core1_vectors_end_ = .\n";
    }
    uc_log::printer::MapFacts facts{file};
    auto const                first = facts.get();
    CHECK(first->block && first->block->address == 0x2000'0100U && first->block->totalBuffers == 1,
          "the block");
    CHECK(first->announce == 0x2000'2cfcU && first->epoch == 0x2000'0000U,
          "the announced-reset block and the epoch");
    CHECK(first->loggedBoots == 0x2000'0004U, "the logged count: the word after the epoch");
    CHECK(first->ledger && first->ledger->address == 0x2007'9780U && first->ledgers == 1,
          "the ledger");
    CHECK(first->places.buildId && first->places.buildId->bootWords == 0x2000'0000U
            && first->places.buildId->note == 0x1000'5968U,
          "the build id: the boot words and the note");
    CHECK(first->places.vectors && first->places.vectors->boot == 0x1000'0000U
            && first->places.vectors->core1Begin == 0x1000'0128U
            && first->places.vectors->core1End == 0x1000'02D0U,
          "the vector tables of both cores");
    CHECK(facts.get() == first, "an unchanged file is not read again");
    CHECK(first->map->error.empty() && first->map->symbols.find("uc_log_boot_words") != nullptr,
          "the parse is handed on");
    // the rebuild's time stamp is set, not waited for: a second after the rewrite's own, so it differs from the first
    // file's whatever the file system's resolution (no clock read, no sleep)
    {
        std::ofstream out{file};
        out << "20000400 20000400       48     1                 uc_log::Detail::rttControlBlock\n";
    }
    std::filesystem::last_write_time(file,
                                     std::filesystem::last_write_time(file)
                                       + std::chrono::seconds{1});
    auto const second = facts.get();
    CHECK(second != first && second->block && second->block->address == 0x2000'0400U
            && !second->announce && !second->epoch && !second->loggedBoots && !second->ledger
            && !second->places.buildId && !second->places.vectors,
          "a rebuilt map is read again");
    // the facts of the build that runs, held over the rebuild
    facts.hold(first);
    CHECK(facts.get() == first && facts.ofFile() == second,
          "held: given to everybody, the file's on demand");
    facts.hold(nullptr);
    CHECK(facts.get() == second, "held no more: the file's");
    std::filesystem::remove(file);
    CHECK(!facts.get()->block && !facts.get()->map->error.empty(),
          "a map that went: said, not the old one");
}

// The reader asks these of the image (ImageSource), and what it does by them - ends a wait, calls broken bytes at a full
// ring's end the target's cut - hangs on each being asked of the map as it is now.
void answersTheReader() {
    auto const file  = std::filesystem::temp_directory_path()
                     / ("uc_log_map_image_" + std::to_string(::getpid()) + ".map");
    auto       at    = std::chrono::seconds{0};
    auto const write = [&](std::string_view more) {
        std::ofstream{file}
          << "20000100 20000100       30     1                 uc_log::Detail::rttControlBlock\n"
          << more;
        at += std::chrono::seconds{1};
        std::filesystem::last_write_time(file, std::filesystem::last_write_time(file) + at);
    };
    static constexpr std::string_view ledger{
      "20079780 20079780       30     1                 uc_log::Detail::LossMembers<B, L, "
      "2u>::lossLedger\n"};
    write(
      "20002cfc 20002cfc       10     1                 kvasir_announced_reset\n"
      "20000000 20000000        8     4                 uc_log_boot_words\n"
      "10000000 10000000        0     1         _LINKER_vectors_start_ = .\n");
    uc_log::printer::MapFacts    facts{file};
    uc_log::printer::ImageSource image{.block = {}, .hexFile = {}, .catalog = {}};
    uc_log::printer::answerFromMap(image, facts);
    CHECK(image.announcedReset() == 0x2000'2CFCU && image.rttEpoch() == 0x2000'0000U
            && image.loggedBoots() == 0x2000'0004U,
          "the announced-reset block, the epoch, the logged count");
    CHECK(image.vectorTables() && image.vectorTables()->boot == 0x1000'0000U, "the vector table");
    CHECK(image.cutsRecords(), "no loss ledger: a full ring cuts its records");
    write(ledger);
    CHECK(!image.cutsRecords(), "a rebuild with a loss ledger: it drops whole ones, and counts");
    CHECK(!image.vectorTables() && !image.rttEpoch(), "and its map has no such symbols");
    write(std::string{ledger} + std::string{ledger});
    CHECK(!image.cutsRecords(), "two ledgers: neither is read, but it counts");
    std::filesystem::remove(file);
    CHECK(!image.cutsRecords(), "no map: nothing is known of its rings");
}
}   // namespace

int main(int    argc,
         char** argv) {
    return uc_log::test::run(argc,
                             argv,
                             {
                               {          "shapes",           shapes},
                               { "cachedAndReread",  cachedAndReread},
                               {"answersTheReader", answersTheReader},
    });
}
