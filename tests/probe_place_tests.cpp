// uc_log/probe/PlaceKeeper.hpp: a printer's place in a probe's stream as far as its log file has it - the file's text
// read back exactly and nothing else taken, the place of a snapshot with the bytes its decoder held unfinished, a
// snapshot of a place before not taken, the file replaced whole.
#include "support/Check.hpp"
#include "uc_log/probe/PlaceKeeper.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
using uc_log::probe::BootImage;
using uc_log::probe::BootWords;
using uc_log::probe::KeptPlace;
using uc_log::probe::PlaceKeeper;
namespace placeFile = uc_log::probe::placeFile;

KeptPlace somePlace() {
    return KeptPlace{
      .serial  = 0x00C0'FFEE,
      .run     = 0x0000'0001,
      .block   = 0x2000'1000,
      .target  = "RP2350_M33_0",
      .token   = 0x0000'0001'0000'0002,
      .had     = 1234,
      .next    = 1300,
      .said    = std::nullopt,
      .session = 3,
      .epoch   = 7,
      .fenced  = true,
      .between = false,
      .boots
      = BootWords{.logged = 0x0009'0007, .check = 0xFFF6'FFF8, .build = 0x8000'0000'0000'0001},
      .read        = uc_log::probe::ReadBoot{.epoch = 0x0005'0007, .logged = 0x0008'0005},
      .handed      = {100, 0xFFFF'FFFF},
      .more        = {1, 0},
      .carry       = {{.bytes = {std::byte{0x00}, std::byte{0xA5}, std::byte{0xFF}}}, {}},
      .strings     = 0xFEDC'BA98'7654'3210,
      .image       = BootImage{.epoch = 0xABCD'1234, .build = 0x0123'4567'89AB'CDEF},
      .buffers     = 3,
      .epochAt     = 0x2000'0F00,
      .announcedAt = 0x2000'0E00,
      .logRings    = {0, 1},
      .log         = {.file = "/a log/of now.rttlog", .size = 4711, .ahead = {{0, 12}, {1, 3}}}
    };
}

std::vector<std::byte> bytes(std::initializer_list<unsigned> values) {
    std::vector<std::byte> out;
    for(auto const v : values) { out.push_back(static_cast<std::byte>(v)); }
    return out;
}

// Which boots ran the same image, by the build ids their boot words hold XOR their epochs.
void images() {
    using uc_log::probe::sameImage;
    constexpr std::uint64_t id{0x1234'5678'9ABC'DEF0U};
    auto const              of = [](std::uint32_t epoch, std::uint64_t build) {
        return BootImage{.epoch = epoch, .build = build};
    };
    CHECK(sameImage(of(2, id), of(8, id)) == std::optional{true}, "the same build");
    CHECK(sameImage(of(2, id), of(8, id + 1)) == std::optional{false}, "another build");
    CHECK(!sameImage(of(2, id), std::nullopt) && !sameImage(std::nullopt, of(2, id)),
          "a session without the words: not known");
    // the words as an earlier boot left them, read at two epochs: an image without a build id
    auto const left = [&](std::uint32_t epoch) {
        return of(epoch, id ^ ((std::uint64_t{epoch} << 32U) | epoch));
    };
    CHECK(!sameImage(left(2), left(8)), "words neither boot wrote: not known");
    BootWords const words{.logged = 1, .check = 2, .build = id};
    CHECK(BootImage::of(words, 8) == std::optional{of(8, id)} && !BootImage::of(std::nullopt, 8),
          "a boot's image from its words");
    // halted in its start-up at epoch 9: the words of the boot of epoch 8, taken XOR 9
    BootWords const early{.logged = 1, .check = 2, .build = id ^ 0x0000'0001'0000'0001U};
    CHECK(BootImage::of(early, 9) == std::optional{of(8, id)},
          "at an odd epoch: the boot's before");
}

void text() {
    auto const place = somePlace();
    auto const back  = placeFile::parse(placeFile::text(place));
    CHECK(back && *back == place, "a place read back as it was written");
    auto spaced   = place;
    spaced.target = "a name with spaces";
    CHECK(placeFile::parse(placeFile::text(spaced)) == std::optional{spaced},
          "a target's name with spaces in it");
    auto noTarget   = place;
    noTarget.target = "";
    CHECK(!placeFile::parse(placeFile::text(noTarget)), "a place without its target is none");
    auto none = place;
    none.had.reset();
    none.next.reset();
    none.handed.clear();
    none.more.clear();
    none.carry.clear();
    none.strings.reset();
    none.image.reset();
    none.read.reset();
    none.logRings.clear();
    none.log         = {};
    auto const empty = placeFile::parse(placeFile::text(none));
    CHECK(empty && *empty == none, "no block had and no ring");
    // what a decoder holds behind a hole: with a head, and with nothing yet
    auto behind  = place;
    behind.carry = {
      {.bytes = {std::byte{0xA5}}, .behindHole = 12U},
      {               .bytes = {},  .behindHole = 0U}
    };
    auto const holes = placeFile::text(behind);
    CHECK(placeFile::parse(holes) == std::optional{behind}, "a hole in front of either");
    for(std::string_view const to :
        {"hole:12", "hole:12:", "hole::a5", "hole:x:a5", "hole:12:a", "hole:-1:a5", "12:a5"})
    {
        auto bad = holes;
        bad.replace(bad.find("hole:12:a5"), 10, to);
        CHECK(!placeFile::parse(bad), "nor one whose hole is not this format");
    }
    auto const whole = placeFile::text(place);
    bool       cutRefused{true};
    for(std::size_t n = 0; n != whole.size(); ++n) {
        cutRefused = cutRefused && !placeFile::parse(whole.substr(0, n));
    }
    CHECK(cutRefused, "a file cut anywhere is no place");
    CHECK(!placeFile::parse(whole + "more\n"), "nor one with more behind it");
    auto changed = whole;
    changed.replace(changed.find("serial "), 7, "serial x");
    CHECK(!placeFile::parse(changed), "nor one with a field that is no number");
    for(auto const& [from, to] :
        {
          std::pair{"carry 00a5ff",  "carry 00a5f"},
          std::pair{"carry 00a5ff", "carry 00a5fg"},
          std::pair{    "more 1 0",     "more 1 2"},
          std::pair{    "more 1 0",      "more 10"},
          std::pair{   "rings 0 1",   "rings 0  1"},
          std::pair{  "ahead 0:12",    "ahead 012"},
          std::pair{    "log 4711",        "log x"},
          std::pair{"strings FEDC", "strings xEDC"},
          std::pair{  "image ABCD",   "image xBCD"},
          std::pair{ "1234 012345",  "1234_012345"},
          std::pair{"50007 000800", "50007_000800"},
          std::pair{   "read 0005",    "read x005"},
          std::pair{  "00080005\n",   "0008000x\n"},
          std::pair{ " 00080005\n",           "\n"},
          std::pair{"FFF6FFF8 800", "FFF6FFF8_800"}
    })
    {
        auto bad = whole;
        bad.replace(bad.find(from), std::string_view{from}.size(), to);
        CHECK(!placeFile::parse(bad), "nor one whose carry or more is not this format");
    }
    auto zero  = place;
    zero.token = 0;
    CHECK(!placeFile::parse(placeFile::text(zero)), "nor one without a token");
    CHECK(!placeFile::parse(""), "nor an empty file");
}

void file() {
    auto const dir = std::filesystem::temp_directory_path()
                   / ("uc_log_probe_place_tests_" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    auto const                        path = dir / "probe_place";
    uc_log::printer::WrittenLog const log{.file  = dir / "now.rttlog",
                                          .size  = 10,
                                          .ahead = {{0, 2}}};
    {
        PlaceKeeper keeper{path, "RP2350_M33_0"};
        CHECK(!keeper.takeFile(), "no file yet: nothing");
        auto place = somePlace();
        place.had  = 10;
        place.carry.clear();
        auto const number = keeper.snapshot(place);
        keeper.written(number, {{.bytes = bytes({0x41, 0x42})}, {}, {.bytes = bytes({7})}}, log);
        place.log = log;
        place.carry
          = {{.bytes = bytes({0x41, 0x42})}, {}};   // (a ring the place has not: not kept)
        std::ifstream in{path};
        std::string   text{std::istreambuf_iterator<char>{in}, {}};
        CHECK(placeFile::parse(text) == std::optional{place},
              "the snapshot's place in the file, with the bytes the decoder held unfinished");
        CHECK(!std::filesystem::exists(std::filesystem::path{path}.concat(".new")),
              "nothing beside it");
        keeper.written(number, {}, log);
        std::ifstream again{path};
        std::string   still{std::istreambuf_iterator<char>{again}, {}};
        CHECK(still == text, "a snapshot counts once");
        // snapshots: a later one written takes the earlier ones with it; one of a place before a restart is not taken
        auto other     = place;
        other.had      = 20;
        auto const one = keeper.snapshot(other);
        other.had      = 30;
        auto const two = keeper.snapshot(other);
        keeper.written(two, {}, log);
        keeper.written(one, {}, log);
        auto const latest = [&] {
            std::ifstream f{path};
            return placeFile::parse(std::string{std::istreambuf_iterator<char>{f}, {}});
        };
        CHECK(latest().value_or(KeptPlace{}).had == std::optional<std::uint64_t>{30},
              "the later snapshot's place stays: an earlier one written after it is not taken");
        keeper.reads(other.id());
        other.had        = 35;
        auto const three = keeper.snapshot(other);
        keeper.reads(other.id());
        keeper.written(three, {}, log);
        CHECK(latest().value_or(KeptPlace{}).had == std::optional<std::uint64_t>{35},
              "the next source on the same stream: the snapshot counts");
        other.had          = 40;
        auto const old     = keeper.snapshot(other);
        auto       another = place;
        ++another.token;
        keeper.begin(another, std::nullopt);
        keeper.written(old, {}, log);
        CHECK(latest().value_or(KeptPlace{}).had == std::optional<std::uint64_t>{35},
              "a snapshot of the place before another one began is not taken");
    }
    {
        PlaceKeeper keeper{path, "RP2350_M33_0"};
        auto const  kept = keeper.takeFile();
        CHECK(kept && kept->has_value() && (*kept)->had == std::optional<std::uint64_t>{35},
              "a printer started after it reads it");
        CHECK(!keeper.takeFile(), "once");
    }
    {
        // the log directory changed at run time: the place goes along, none is left behind
        auto const  moved = dir / "moved";
        PlaceKeeper keeper{path, "RP2350_M33_0"};
        std::filesystem::create_directories(moved);
        auto place = somePlace();
        place.had  = 50;
        static_cast<void>(keeper.takeFile());
        keeper.written(keeper.snapshot(place),
                       {},
                       {.file = moved / "now.rttlog", .size = 5, .ahead = {}});
        std::ifstream in{moved / "probe_place"};
        std::string   text{std::istreambuf_iterator<char>{in}, {}};
        auto const    there = placeFile::parse(text);
        CHECK(there && there->had == std::optional<std::uint64_t>{50}
                && there->log.file == moved / "now.rttlog"
                && keeper.file() == moved / "probe_place",
              "a place written into another directory is kept there");
        CHECK(!std::filesystem::exists(path), "and not in the old one");
    }
    {
        std::ofstream out{path, std::ios::trunc};
        out << "uc_log probe place\nserial 1\n";
    }
    {
        PlaceKeeper keeper{path, "RP2350_M33_0"};
        auto const  kept = keeper.takeFile();
        CHECK(kept && !kept->has_value() && kept->error().contains("holds no place"),
              "a cut file: said why");
    }
    {
        PlaceKeeper keeper{dir / "no_such_dir" / "probe_place", "RP2350_M33_0"};
        keeper.written(keeper.snapshot(somePlace()), {}, {});
        auto const trouble = keeper.takeTrouble();
        CHECK(trouble && trouble->contains("a printer started after this one begins a new place"),
              "a file that cannot be written: said");
        auto place = somePlace();
        place.had  = 99;
        keeper.written(keeper.snapshot(place), {}, {});
        CHECK(!keeper.takeTrouble(), "once an episode");
    }
    std::filesystem::remove_all(dir);
}
}   // namespace

int main(int    argc,
         char** argv) {
    return uc_log::test::run(argc,
                             argv,
                             {
                               {"images", images},
                               {  "text",   text},
                               {  "file",   file},
    });
}
