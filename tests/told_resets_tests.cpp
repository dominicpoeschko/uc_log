// printer/reader/ToldResets.hpp: a reset told by the core's flag is not told again where its boot change is read later
// (a source that lags behind the target), and no other one is kept back for it.
#include "support/Check.hpp"
#include "uc_log/printer/reader/ToldResets.hpp"

#include <cstdint>
#include <cstdio>
#include <optional>

namespace {

using uc_log::printer::reader::ToldResets;

// The epoch moves by two a boot: 10, 12, 14 ...

void once() {
    ToldResets told;
    told.connected(10);
    CHECK(!told.bootRead(10), "a boot change no flag told is told");
    told.connected(12);
    told.told(12);
    told.connected(14);
    CHECK(told.bootRead(12), "the reset told by the flag, its boot change read a session later");
    told.connected(14);
    CHECK(!told.bootRead(14), "the next boot change is another reset");
}

void severalAhead() {
    ToldResets told;
    told.connected(10);
    told.told(10);
    told.connected(12);
    told.toldAtBegin(10);   // a second reset as the lagging session begins
    told.connected(14);
    CHECK(told.bootRead(10), "the first one's boot change");
    told.connected(14);
    CHECK(told.bootRead(12), "the second one's");
    told.connected(14);
    CHECK(!told.bootRead(14), "and no third");
}

void wentByBetweenSessions() {
    ToldResets told;
    told.connected(10);
    told.told(10);
    // a source that was not behind: the next session reads the new boot already
    told.connected(12);
    CHECK(!told.bootRead(12), "a reset of the new boot is told");

    told.connected(14);
    told.told(14);
    told.connected(16);
    told.told(14);
    told.connected(20);
    CHECK(told.bootRead(16), "one of two went by between two sessions, the other one is read");
    told.connected(20);
    CHECK(!told.bootRead(18), "and nothing is kept back behind them");
}

// Whether the end of the boot `reading` is known for the reset told as a session of that boot began, the target in
// the boot `live` as the connection did.
bool knownAtItsEnd(ToldResets::Epoch live,
                   ToldResets::Epoch reading,
                   std::uint32_t     then) {
    ToldResets told;
    told.connected(live);
    told.toldAtBegin(reading);
    told.connected(then);
    return told.bootRead(reading);
}

void atTheBegin() {
    CHECK(knownAtItsEnd(14, 14, 16),
          "a reset of the boot the target was in as the connection began");
    CHECK(knownAtItsEnd(14, 12, 16), "or of a later one than the session reads");
    CHECK(!knownAtItsEnd(10, 12, 14),
          "one in front of the boot the session reads: its own end is another");
    CHECK(!knownAtItsEnd(13, 14, 16), "in front of one that was setting its block up");
    CHECK(!knownAtItsEnd(0xFFFF'FFFEU, 0, 2), "newer across the wrap");
    CHECK(knownAtItsEnd(0, 0xFFFF'FFFEU, 0), "older across the wrap");
}

void unknownEpochs() {
    CHECK(!knownAtItsEnd(std::nullopt, 10, 12),
          "nothing known of the target: nothing is kept back");
    CHECK(!knownAtItsEnd(10, std::nullopt, 12), "nothing known of the session: the same");
    ToldResets told;
    told.connected(8);
    told.connected(8);
    told.told(std::nullopt);
    told.connected(10);
    told.connected(10);
    CHECK(!told.bootRead(10), "a reset told in a boot of no known epoch keeps none back");
    told.connected(10);
    told.told(10);
    told.connected(12);
    told.told(10);
    told.connected(14);
    CHECK(!told.bootRead(std::nullopt), "a boot of no known epoch is told, whatever was ahead");
}

void stillInTheBootRom() {
    ToldResets told;
    told.connected(10);
    told.told(10);
    // the connection behind is there before the new boot has set its block up
    told.connected(10);
    CHECK(told.bootRead(10),
          "the epoch of the ended boot is still in RAM: its end is the reset told");
    // the target came to the boot the session reads: what was told cannot be ahead of it
    told.connected(7);
    told.told(8);
    told.connected(8);
    CHECK(!told.bootRead(8), "nothing lies ahead of the boot the target has come to");
}

}   // namespace

int main(int    argc,
         char** argv) {
    return uc_log::test::run(argc,
                             argv,
                             {
                               {                 "once",                  once},
                               {         "severalAhead",          severalAhead},
                               {"wentByBetweenSessions", wentByBetweenSessions},
                               {           "atTheBegin",            atTheBegin},
                               {        "unknownEpochs",         unknownEpochs},
                               {    "stillInTheBootRom",     stillInTheBootRom},
    });
}
