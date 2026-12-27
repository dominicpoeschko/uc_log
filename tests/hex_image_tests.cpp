#include "support/Check.hpp"
#include "uc_log/printer/HexImage.hpp"

#include <cstdio>
#include <sstream>
#include <vector>

using namespace uc_log::printer;

int main() {
    // zlib's check value: crc32("123456789") = 0xCBF43926
    {
        std::string_view const text{"123456789"};
        CHECK(crc32(std::as_bytes(std::span{text})) == 0xCBF43926U, "crc32 is zlib's");
        auto const head = crc32(std::as_bytes(std::span{text.substr(0, 4)}));
        CHECK(crc32(std::as_bytes(std::span{text.substr(4)}), head) == 0xCBF43926U,
              "crc32 continues over pieces");
    }

    std::string const hex
      = ":020000041000EA\n"
        ":0400000001020304F2\n"
        ":0400040005060708DE\r\n"
        ":020000042000DA\n"
        ":02000000AABB99\n"
        ":0400000510000101E5\n"
        ":00000001FF\n";
    std::istringstream in{hex};
    auto const         image = parseIntelHex(in);
    CHECK(image.has_value(), "the file parses");
    if(image) {
        CHECK(image->size() == 2, "records that touch are one segment");
        CHECK((*image)[0].address == 0x10000000 && (*image)[0].data.size() == 8
                && (*image)[0].data[7] == std::byte{8},
              "linear base address and data");
        CHECK((*image)[1].address == 0x20000000 && (*image)[1].data.size() == 2, "second segment");
        // the id the printer names a build by; Kvasir_SDK tools/test_kvasir_bench.py holds kvasir_bench's
        // hex_build_id of this same file to the same literal
        CHECK(imageCrc(*image) == 0x1c6c'3b4bU, "the build id");

        auto const flash = [](std::uint32_t address, std::span<std::byte> out) {
            for(std::size_t i = 0; i != out.size(); ++i) {
                out[i] = static_cast<std::byte>(address - 0x10000000 + i + 1);
            }
            return true;
        };
        auto const same = compareImage(*image, flash);
        CHECK(same.result == ImageCheck::Result::match && same.comparedBytes == 8,
              "the flash part matches; the SRAM part is not looked at");
        auto const other = compareImage(*image, [&](std::uint32_t a, std::span<std::byte> out) {
            flash(a, out);
            out[5] = std::byte{0};
            return true;
        });
        CHECK(other.result == ImageCheck::Result::different && other.firstDifference == 0x10000005,
              "another firmware: where it differs first");
        // a flashing cut part way leaves its head written and the replaced image's end behind: compared from the
        // end, the first read finds it - on a target whose flash reads slowly (an image that never set its clocks
        // up) a compare from the front read most of the image first
        {
            // two segments (a gap between them): the later one is read first, its last chunk first
            std::vector<HexSegment> big{
              HexSegment{.address = 0x1000'0000, .data = {}},
              HexSegment{.address = 0x1000'4000, .data = {}}
            };
            big[0].data.resize(2 * 4096);
            big[1].data.resize(3 * 4096);
            for(auto& segment : big) {
                for(std::size_t i = 0; i != segment.data.size(); ++i) {
                    segment.data[i] = static_cast<std::byte>(i * 3U);
                }
            }
            unsigned   reads = 0;
            auto const cut   = compareImage(big, [&](std::uint32_t a, std::span<std::byte> out) {
                ++reads;
                auto const& segment = a >= 0x1000'4000U ? big[1] : big[0];
                for(std::size_t i = 0; i != out.size(); ++i) {
                    auto const at = a - segment.address + i;
                    out[i]        = &segment == &big[1] && at >= 2 * 4096 + 10 ? std::byte{0xFF}
                                                                               : segment.data[at];
                }
                return true;
            });
            CHECKF(cut.result == ImageCheck::Result::different && reads == 1
                     && cut.firstDifference == 0x1000'4000U + (2 * 4096) + 10,
                   "a flash cut part way: found by the first read, from the end (%u reads)",
                   reads);
        }
        // which reads a compare makes, in their order: the addresses, and how it ended
        {
            static constexpr std::uint32_t base = 0x1000'0000U;
            static constexpr std::size_t   kb4  = 4096;
            std::vector<HexSegment>        image8{
              HexSegment{.address = base, .data = {}}
            };
            image8[0].data.resize((7 * kb4) + 100);   // the last chunk is a short one
            for(std::size_t i = 0; i != image8[0].data.size(); ++i) {
                image8[0].data[i] = static_cast<std::byte>(i * 7U);
            }
            std::vector<std::uint32_t> asked;
            // the target: the image, but for [from, to) of it
            auto const target = [&](std::size_t from, std::size_t to) {
                asked.clear();
                return [&, from, to](std::uint32_t a, std::span<std::byte> out) {
                    asked.push_back(a - base);
                    for(std::size_t i = 0; i != out.size(); ++i) {
                        auto const at = a - base + i;
                        out[i]        = image8[0].data[at]
                                      ^ (at >= from && at < to ? std::byte{1} : std::byte{0});
                    }
                    return true;
                };
            };
            using Reads = std::vector<std::uint32_t>;
            // a small image flashed over this big one: its whole end is still there
            auto const small = compareImage(image8, target(0, 2 * kb4));
            CHECKF(
              small.result == ImageCheck::Result::different && small.firstDifference == base
                && asked == Reads({7 * kb4, 0}),
              "a small image over the big one: the second read, the image's first chunk, finds "
              "it (%zu reads)",
              asked.size());
            // another build of it, different only where it says so: the chunk named is read first
            auto const otherBuild = compareImage(image8,
                                                 target((3 * kb4) + 8, (3 * kb4) + 16),
                                                 {.firstAt = base + (3 * kb4) + 10});
            CHECKF(otherBuild.result == ImageCheck::Result::different
                     && otherBuild.firstDifference == base + (3 * kb4) + 8
                     && asked == Reads({3 * kb4}),
                   "another build: known by the chunk of the build id (%zu reads)",
                   asked.size());
            // equal: every chunk once, whatever the order
            auto const equal = compareImage(image8, target(0, 0), {.firstAt = base + (3 * kb4)});
            CHECK(equal.result == ImageCheck::Result::match
                    && equal.comparedBytes == image8[0].data.size()
                    && asked
                         == Reads({3 * kb4, 7 * kb4, 0, 6 * kb4, 5 * kb4, 4 * kb4, 2 * kb4, kb4}),
                  "the same image: the named chunk, the last, the first, the rest from the end - "
                  "each once");
            static_cast<void>(compareImage(image8, target(0, 0), {.firstAt = base + kb4}));
            CHECK(asked.size() == 8 && asked.front() == kb4,
                  "an address right behind a chunk is the next one's");
            auto const outside = compareImage(image8, target(0, 0), {.firstAt = base - 1});
            CHECK(outside.result == ImageCheck::Result::match && asked.size() == 8
                    && asked.front() == 7 * kb4,
                  "a named address in front of the image: no chunk of it, the order as without");
            static_cast<void>(
              compareImage(image8,
                           target(0, 0),
                           {.firstAt = base + static_cast<std::uint32_t>(image8[0].data.size())}));
            CHECK(asked.size() == 8 && asked.front() == 7 * kb4, "nor one behind its end");

            // left: asked in front of every read, and once more where a read failed
            unsigned   mayRead = 3;
            auto const leave   = [&] { return mayRead-- == 0; };
            auto const left    = compareImage(image8, target(0, 0), {.leave = leave});
            CHECK(left.result == ImageCheck::Result::left && asked.size() == 3,
                  "leave: no read behind it");
            bool       waiting = false;
            auto const gaveUp  = compareImage(image8,
                                              [&](std::uint32_t, std::span<std::byte>) {
                                                 waiting = true;
                                                 return false;
                                              },
                                              {.leave = [&] { return waiting; }});
            CHECK(gaveUp.result == ImageCheck::Result::left,
                  "leave in a read that fails for it: left, not unreadable");
            auto const failed
              = compareImage(image8,
                             [](std::uint32_t, std::span<std::byte>) { return false; },
                             {.leave = [] { return false; }});
            CHECK(failed.result == ImageCheck::Result::unreadable
                    && failed.error == "cannot read target memory",
                  "a failed read with nothing waiting: unreadable");
            // the cached view is left as the flash is
            unsigned   untilCached = 9;
            auto const both
              = checkFlash(image8,
                           [&](std::uint32_t a, std::span<std::byte> out) {
                               return target(0, 0)(a >= 0x1300'0000U ? a - 0x0300'0000U : a, out);
                           },
                           0x0300'0000U,
                           {.leave = [&] { return untilCached-- == 0; }});
            CHECK(both.flash.result == ImageCheck::Result::match && both.left(),
                  "leave in the cached view's compare: left");
            unsigned   none = 0;
            auto const atOnce
              = checkFlash(image8, target(0, 0), 0, {.leave = [&] { return none == 0; }});
            CHECK(atOnce.left() && asked.empty(), "leave in the flash's: left, nothing read");
        }
        auto const dead
          = compareImage(*image, [](std::uint32_t, std::span<std::byte>) { return false; });
        CHECK(dead.result == ImageCheck::Result::unreadable, "a target that cannot be read");

        // a flash behind a cache, its uncached alias 0x03000000 above: one cache line that is not the flash's
        static constexpr std::uint32_t alias     = 0x0300'0000U;
        auto const                     staleLine = [&](std::uint32_t a, std::span<std::byte> out) {
            flash(a >= 0x1300'0000U ? a - alias : a, out);
            if(a <= 0x1000'0004U && a + out.size() > 0x1000'0004U) {
                out[0x1000'0004U - a] = std::byte{0xEE};
            }
            return true;
        };
        auto const stale = checkFlash(*image, staleLine, alias);
        CHECK(
          stale.flash.result == ImageCheck::Result::match && stale.cacheDiffers()
            && stale.cached.firstDifference == 0x10000004,
          "the flash matches through the alias, the cached view does not: said as a cache line");
        auto const clean = checkFlash(
          *image,
          [&](std::uint32_t a, std::span<std::byte> out) {
              return flash(a >= 0x1300'0000U ? a - alias : a, out);
          },
          alias);
        CHECK(clean.flash.result == ImageCheck::Result::match && !clean.cacheDiffers(),
              "flash and cache agree");
        auto const otherFlash = checkFlash(
          *image,
          [&](std::uint32_t a, std::span<std::byte> out) {
              flash(a >= 0x1300'0000U ? a - alias : a, out);
              if(a >= 0x1300'0000U) { out[1] = std::byte{0}; }
              return true;
          },
          alias);
        CHECK(otherFlash.flash.result == ImageCheck::Result::different
                && otherFlash.flash.firstDifference == 0x10000001 && !otherFlash.cacheDiffers(),
              "another firmware in the flash is judged by the flash, at the image's own address");
        auto const noAlias = checkFlash(*image, staleLine, 0);
        CHECK(noAlias.flash.result == ImageCheck::Result::different,
              "without an alias the cached view is all there is");
    }

    std::istringstream broken{":0400000001020304F3\n"};
    CHECK(!parseIntelHex(broken).has_value(), "a wrong checksum is an error");

    return uc_log::test::report();
}
