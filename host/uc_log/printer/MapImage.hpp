#pragma once

// What an ImageSource asks of the image's map alone (printer/MapFacts.hpp), each answer from the map as it is then.

#include "uc_log/printer/MapFacts.hpp"
#include "uc_log/printer/RttReader.hpp"

namespace uc_log::printer {

/// `mapFacts` answers `image` the blocks and words the image may have in RAM, its vector tables, and whether a full ring
/// cuts its records. The RTT control block, which it must have, stays the caller's: one that is not found is an error.
/// `mapFacts` outlives what reads by `image`.
inline void answerFromMap(ImageSource& image,
                          MapFacts&    mapFacts) {
    // a firmware that announces its own resets (Kvasir_SDK Runtime/AnnouncedReset.hpp) has the block in its map
    image.announcedReset = [&mapFacts] { return mapFacts.get()->announce; };
    // the image's RTT epoch (detail/RttEpoch.hpp): fences the printer's ring accesses against a re-init
    image.rttEpoch = [&mapFacts] { return mapFacts.get()->epoch; };
    // the image's count of boots that logged (BootLog.hpp): the boots nobody read are counted by it, exactly
    image.loggedBoots = [&mapFacts] { return mapFacts.get()->loggedBoots; };
    // by the vector table the core uses a boot is known to run (reader/EndedBoot.hpp)
    image.vectorTables = [&mapFacts] { return mapFacts.get()->places.vectors; };
    // an image without a loss ledger logs with LossPolicy::Silent: a full ring cuts its records
    image.cutsRecords = [&mapFacts] {
        auto const facts = mapFacts.get();
        return facts->block.has_value() && facts->ledgers == 0;
    };
}

}   // namespace uc_log::printer
