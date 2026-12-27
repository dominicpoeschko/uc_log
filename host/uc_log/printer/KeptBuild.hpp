#pragma once

// The files of the build the target runs, kept in memory: the map's facts, the hex file's image, the string catalog.
//
// A build under a running printer writes all three anew, and nobody flashes the target: it runs the build before,
// whose log has other strings, whose control block, epoch and loss ledger may be elsewhere. Those files are gone from
// the disk, and at the next reset the log could not be decoded any more. So the printer keeps the files of one build,
// the last one that said "match" at a session start or that it downloaded, and begins a session with them while the
// target runs that build and the tree holds another one. The verdict is FirmwareState::earlier then, with the kept
// build's CRC: the log is right, the files in the tree are not what the target runs, and that is said.
//
// Which of the two runs, the image says (printer/RunningImage.hpp); one without a build id is not kept:
// - The build id in the boot words, written for another RTT epoch than the one the kept build was seen with: it booted
//   since. RAM keeps the words when another image is flashed, so the same epoch says nothing.
// - The build-id note at its place in the target's memory, read once a boot had time for its start-up.
// Where neither can be read the kept files are used too, and the verdict is "unchecked": the kept build was seen to
// run, the tree's was not.
//
// A link that failed, or one whose hex file is still to come, leaves a new map beside the kept build's hex file: that
// file is what the target runs, so the verdict stays "match", and the kept files go with it.
//
// Within a session the files in use never change. Between two sessions the tree's files win where the target runs them.
// Nothing is written to the disk: a printer started after the rebuild has no copy of the build before.

#include "uc_log/detail/BuildId.hpp"
#include "uc_log/detail/Lifetimebound.hpp"
#include "uc_log/printer/Catalog.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/FirmwareCheck.hpp"
#include "uc_log/printer/HexImage.hpp"
#include "uc_log/printer/Le32.hpp"
#include "uc_log/printer/MapFacts.hpp"
#include "uc_log/printer/RamImage.hpp"
#include "uc_log/printer/RttReader.hpp"
#include "uc_log/printer/RunningImage.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace uc_log::printer {

/// Which build's files a session works with. From the reader thread; what other threads ask goes through MapFacts and
/// FirmwareCheck.
class KeptBuild {
public:
    using Clock = printer::Clock;

    static constexpr auto noteRecheck = std::chrono::seconds{2};
    /// A tree whose files are no whole build is read again behind that while they stay as they are.
    static constexpr auto treeRecheck = std::chrono::seconds{1};

    /// What the printer was started with, beside the map (MapFacts).
    struct Files {
        std::string           hex;
        std::filesystem::path catalog;
        bool                  ramImage{};
    };

    /// `emit`: FirmwareCheck's.
    KeptBuild(Files                     files,
              MapFacts& mapFacts        UC_LOG_LIFETIMEBOUND,
              FirmwareCheck& check      UC_LOG_LIFETIMEBOUND,
              FirmwareCheck::EmitF emit UC_LOG_LIFETIMEBOUND)
      : files_{std::move(files)}
      , mapFacts_{mapFacts}
      , check_{check}
      , emit_{std::move(emit)} {}

    KeptBuild(KeptBuild const&)            = delete;
    KeptBuild& operator=(KeptBuild const&) = delete;

    /// At each session start: the firmware check, and from it the files of this session (ImageSource::onSessionStart).
    void sessionStart(DirectMemoryRead const& read,
                      LeaveCheck const&       leave) {
        auto const tree   = ofTree();
        bool const opened = std::exchange(gateOpened_, false);
        if(rebuilt(tree.get())) {
            // the boot the gate opened for a moment ago needs no second look
            auto const runs = opened && epochOf(*kept_, read) == keptEpoch_
                              ? Runs::kept
                              : awaitBoot(tree.get(), read, leave);
            nextNoteLook_   = Clock::now() + noteRecheck;
            if(runs == Runs::unknown && leave && leave()) { return; }
            if(runs != Runs::another) {
                takeKept(runs, tree.get(), read);
                return;
            }
        }
        if(inUse_ != tree) { use(nullptr); }
        bool said = false;
        check_.check(
          files_.hex,
          files_.ramImage,
          read,
          [&](control::FirmwareState state, std::string const& text, bool isError) {
              said = true;
              emit_(state, text, isError);
          },
          mapFacts_.get()->places,
          leave);
        // (written anew under the check: it may have been about either)
        bool const ofThese = said && tree && written() == tree->times;
        auto const state   = check_.get().state;
        if(ofThese && state == control::FirmwareState::match) {
            kept_      = tree;
            keptEpoch_ = epochOf(*tree, read);
        }
        use(ofThese && state != control::FirmwareState::different ? tree : nullptr);
    }

    /// Whether the log may be decoded (ImageSource::decodeGate): FirmwareCheck::gate, or the target runs the kept build
    /// by now - a loader in front of it took longer than the session start waited, or it is flashed again. Its files
    /// are in use from then on: the session may begin with no other check. Its note in the flash is looked at every
    /// noteRecheck: a boot ROM may drive the flash.
    bool gate(DirectMemoryRead const& read,
              LeaveCheck const&       leave) {
        if(inUse_) { return true; }   // the session start's verdict
        if(kept_ && check_.get().state == control::FirmwareState::different) {
            if(auto const tree = ofTree(); rebuilt(tree.get())) {
                auto       runs = bootedSince(tree.get(), read);
                auto const now  = Clock::now();
                if(runs == Runs::unknown && now >= nextNoteLook_) {
                    runs          = onTarget(read);
                    nextNoteLook_ = now + noteRecheck;
                }
                if(runs == Runs::kept) {
                    takeKept(runs, tree.get(), read);
                    gateOpened_ = true;
                    return true;
                }
            }
        }
        return check_
          .gate(files_.hex, files_.ramImage, read, emit_, mapFacts_.get()->places, leave);
    }

    /// The strings of the files in use, for a session that begins; the tree's are read anew at every call.
    [[nodiscard]] std::expected<std::shared_ptr<Catalog const>,
                                std::string>
    catalog() {
        gateOpened_ = false;
        if(inUse_) { return inUse_->catalog; }
        return loadCatalog(files_.catalog).transform([](Catalog&& loaded) {
            return std::make_shared<Catalog const>(std::move(loaded));
        });
    }

    /// What the image of the files in use holds from `address` on, `size` bytes at most (ImageSource::constants);
    /// nullopt: nothing there, or no files in use - nobody knows whether the tree's are what the target runs.
    [[nodiscard]] std::optional<std::vector<std::byte>> constants(std::uint32_t address,
                                                                  std::size_t   size) const {
        if(!inUse_) { return std::nullopt; }
        for(auto const& s : inUse_->image) {
            if(address < s.address || address - s.address >= s.data.size()) { continue; }
            return s.data | std::views::drop(address - s.address) | std::views::take(size)
                 | std::ranges::to<std::vector>();
        }
        return std::nullopt;
    }

    /// At every look for a boot's control block (ImageSource::stillWaiting): once another image is on the target, the
    /// block of the files in use is waited for in vain. The files change with the build that booted, by the ids in RAM
    /// alone: a boot ROM may drive the flash. True: they changed.
    bool stillWaiting(DirectMemoryRead const& read) {
        auto const tree = kept_ ? ofTree() : nullptr;
        if(!rebuilt(tree.get())) {
            return inUse_ != kept_ && use(nullptr);   // never matched: the tree's of that session
        }
        switch(bootedSince(tree.get(), read)) {
        case Runs::kept:    return use(kept_);
        case Runs::another: return use(nullptr);
        case Runs::unknown: break;
        }
        return false;
    }

    /// The hex file, for a download that begins now: what was kept is on the target no more.
    [[nodiscard]] std::string toDownload() {
        download_ = ofTree();
        kept_.reset();
        return files_.hex;
    }

    /// That download is done: its files are kept, whatever becomes of the tree before the image is seen to run.
    void downloaded() {
        kept_ = std::exchange(download_, nullptr);
        keptEpoch_.reset();
        use(kept_);
    }

    /// Where the image starts that the next flash or reset of one that lives in RAM loads: the tree's, whatever is in
    /// use.
    [[nodiscard]] RamImageStartResult ramImageStart() {
        return printer::ramImageStart(*mapFacts_.ofFile()->map, files_.hex);
    }

    [[nodiscard]] bool isRamImage() const { return files_.ramImage; }

private:
    // The files' write times. A build writes the map first (the link), then the hex file, then the catalog.
    struct Times {
        std::optional<std::filesystem::file_time_type> map;
        std::optional<std::filesystem::file_time_type> hex;
        std::optional<std::filesystem::file_time_type> catalog;

        bool operator==(Times const&) const = default;

        // all there, none left over from the build before
        [[nodiscard]] bool ofOneBuild() const {
            return map && hex && catalog && *hex >= *map && *catalog >= *map;
        }
    };

    struct Build {
        Times                                  times;
        std::shared_ptr<MapFacts::Facts const> facts;   // with the build id
        std::vector<HexSegment>                image;
        std::shared_ptr<Catalog const>         catalog;
        BuildId                                id;
        BuildIdPlace                           at;
        std::uint32_t                          crc;
        std::string                            built;   // when, as the messages say it
    };

    // What the target runs, or starts at its next boot; `another`: not the kept build, the tree's or a third.
    enum class Runs : std::uint8_t { kept, another, unknown };

    [[nodiscard]] Times written() const {
        auto const timeOf = [](std::filesystem::path const& file) {
            std::error_code ec;
            auto const      time = std::filesystem::last_write_time(file, ec);
            return ec ? std::nullopt : std::optional{time};
        };
        return {.map     = timeOf(mapFacts_.file()),
                .hex     = timeOf(files_.hex),
                .catalog = timeOf(files_.catalog)};
    }

    // The build the tree holds; null: one is being written, or a file is missing, cannot be read or has no build id.
    [[nodiscard]] std::shared_ptr<Build const> ofTree() {
        auto const times = written();
        if(!times.ofOneBuild()) { return nullptr; }
        if(tree_ && tree_->times == times) { return tree_; }
        auto const now = Clock::now();
        if(noBuild_ == times && now < nextTreeRead_) { return nullptr; }
        auto build = readTree(times);
        if(!build) {
            noBuild_      = times;
            nextTreeRead_ = now + treeRecheck;
            return nullptr;
        }
        tree_ = std::move(build);
        return tree_;
    }

    [[nodiscard]] std::shared_ptr<Build const> readTree(Times const& times) const {
        auto const facts = mapFacts_.ofFile();
        if(!facts->places.buildId) { return nullptr; }
        auto image = hexImage();
        if(!image) { return nullptr; }
        auto const id     = buildIdOf(*image, facts->places.buildId->note);
        auto       loaded = loadCatalog(files_.catalog);
        if(!id || !loaded || written() != times) { return nullptr; }
        auto withId      = *facts;
        withId.id        = id;
        auto const crc   = imageCrc(*image);
        auto const built = FirmwareCheck::builtAt(files_.hex);
        return std::make_shared<Build const>(
          Build{.times   = times,
                .facts   = std::make_shared<MapFacts::Facts const>(std::move(withId)),
                .image   = std::move(*image),
                .catalog = std::make_shared<Catalog const>(std::move(*loaded)),
                .id      = *id,
                .at      = *facts->places.buildId,
                .crc     = crc,
                .built   = built});
    }

    [[nodiscard]] std::optional<std::vector<HexSegment>> hexImage() const {
        std::ifstream hex{files_.hex};
        auto          image = parseIntelHex(hex);
        return image ? std::optional{std::move(*image)} : std::nullopt;
    }

    // A build is kept and the tree holds another one, or none yet.
    [[nodiscard]] bool rebuilt(Build const* tree) const {
        return kept_ && (tree == nullptr || tree->crc != kept_->crc);
    }

    // `build`'s files from now on, null: the tree's, each as it is when it is asked. Whether that is a change.
    bool use(std::shared_ptr<Build const> build) {
        if(build == inUse_) { return false; }
        inUse_ = std::move(build);
        mapFacts_.hold(inUse_ ? inUse_->facts : nullptr);
        return true;
    }

    // The target runs the kept build, or nothing says which one: its files are in use, the epoch is that of the boot it
    // was seen in, and it is said. `tree`: the build the tree holds.
    void takeKept(Runs                    runs,
                  Build const*            tree,
                  DirectMemoryRead const& read) {
        keptEpoch_ = epochOf(*kept_, read);
        use(kept_);
        sayKept(runs, tree);
    }

    // The RTT epoch of a boot of `build`, whose id stands in the boot words for it; nullopt: another image's, or
    // none's.
    static std::optional<std::uint32_t> epochOf(Build const&            build,
                                                DirectMemoryRead const& read) {
        std::array<std::byte, bootWordsBytes> words{};
        if(!read(build.at.bootWords, words) || buildIdIn(words) != build.id) {
            return std::nullopt;
        }
        return le32(words);
    }

    // Whether the core is on another image's vector table - or, for an image that lives in RAM, on none: a reset
    // ended it.
    [[nodiscard]] bool anotherTable(DirectMemoryRead const& read) const {
        auto const table
          = FirmwareCheck::lookAt(kept_->image,
                                  read,
                                  ImagePlaces{.vectors = kept_->facts->places.vectors})
              .table;
        return table == TableInUse::another || (files_.ramImage && table == TableInUse::none);
    }

    // By the build ids in RAM: a boot of the tree's build (null: none is whole, so nobody has flashed one), or one
    // the kept build made since it was seen last. That one only where a boot of the tree's build writes over the kept
    // one's id: an id elsewhere stays there under it.
    [[nodiscard]] Runs bootedSince(Build const*            tree,
                                   DirectMemoryRead const& read) const {
        if(tree != nullptr && epochOf(*tree, read)) { return Runs::another; }
        if(tree != nullptr && tree->at.bootWords != kept_->at.bootWords) { return Runs::unknown; }
        auto const epoch = epochOf(*kept_, read);
        return epoch && epoch != keptEpoch_ && !anotherTable(read) ? Runs::kept : Runs::unknown;
    }

    // By the build-id note where the kept build has it; where that cannot be read its id in RAM says it.
    [[nodiscard]] Runs onTarget(DirectMemoryRead const& read) const {
        if(anotherTable(read)) { return Runs::another; }
        auto const want = buildIdNoteOf(kept_->image, kept_->at.note);
        std::array<std::byte, uc_log::Detail::buildIdHashAt + uc_log::Detail::buildIdBytes> there{};
        if(want && read(kept_->at.note + (files_.ramImage ? 0 : check_.uncachedOffset), there)) {
            return std::ranges::equal(there, *want) ? Runs::kept : Runs::another;
        }
        return epochOf(*kept_, read) ? Runs::kept : Runs::unknown;
    }

    // Which runs behind a reset: a boot of either build is waited for as the firmware check does, without a read of the
    // flash meanwhile, then the note is read. `leave` ends it: unknown.
    [[nodiscard]] Runs awaitBoot(Build const*            tree,
                                 DirectMemoryRead const& read,
                                 LeaveCheck const&       leave) const {
        auto const until = Clock::now() + FirmwareCheck::buildIdWait;
        for(;;) {
            if(auto const runs = bootedSince(tree, read); runs != Runs::unknown) { return runs; }
            if(leave && leave()) { return Runs::unknown; }
            if(Clock::now() >= until) { return onTarget(read); }
            Clock::sleep_for(FirmwareCheck::buildIdPoll);
        }
    }

    // The verdict on a session with the kept files. A build that is not the target's is told once as an error, then at
    // every session start as a status line.
    void sayKept(Runs         runs,
                 Build const* tree) {
        // no whole build in the tree: its hex file may be the kept one's still, with a newer map beside it
        auto const hex   = tree == nullptr ? hexImage() : std::nullopt;
        bool const isHex = hex && imageCrc(*hex) == kept_->crc;
        auto const state = runs != Runs::kept ? control::FirmwareState::unchecked
                         : isHex              ? control::FirmwareState::match
                                              : control::FirmwareState::earlier;
        check_.set({.state = state, .build = kept_->crc});
        if(runs != Runs::kept) {
            emit_(state,
                  fmt::format("firmware not checked: the target does not say which image it runs{} "
                              "- this log is decoded with the files of build {:08x}, which it ran "
                              "last and which the printer keeps in memory",
                              isHex ? std::string{}
                                    : fmt::format(", and {} was built anew", files_.hex),
                              kept_->crc),
                  true);
            return;
        }
        if(isHex) {
            emit_(state,
                  fmt::format("firmware matches {} (build {:08x}, built {}), but the map or the "
                              "strings beside it are not that build's (a link that failed, or a "
                              "build under way): decoding with its kept files",
                              files_.hex,
                              kept_->crc,
                              kept_->built),
                  false);
            return;
        }
        auto const times = written();
        if(std::exchange(toldOf_, times) == times) {
            emit_(state,
                  fmt::format("the target still runs the build before {} (build {:08x}, built {}): "
                              "decoding with its kept files",
                              files_.hex,
                              kept_->crc,
                              kept_->built),
                  false);
            return;
        }
        emit_(state,
              fmt::format("⚠ the target does NOT run {} ({}): it runs the build before (build "
                          "{:08x}, built {}) - this log is decoded with that build's files, which "
                          "the printer keeps in memory; flash the target to run the new one",
                          files_.hex,
                          tree != nullptr
                            ? fmt::format("build {:08x}, built {}", tree->crc, tree->built)
                            : std::string{"not whole: it is being built"},
                          kept_->crc,
                          kept_->built),
              true);
    }

    Files                        files_;
    MapFacts&                    mapFacts_;
    FirmwareCheck&               check_;
    FirmwareCheck::EmitF         emit_;
    std::shared_ptr<Build const> tree_;   // the tree's, as read last
    std::optional<Times> noBuild_;        // the tree's files that were no build when they were read
    Clock::time_point    nextTreeRead_{};   // of those
    std::shared_ptr<Build const> kept_;     // the target ran it, or was given it
    std::shared_ptr<Build const> inUse_;   // null: the tree's files, each as it is when it is asked
    std::shared_ptr<Build const> download_;
    std::optional<std::uint32_t> keptEpoch_;      // of the boot the kept build was seen in last
    bool                         gateOpened_{};   // for the kept build, and no session began since
    Clock::time_point            nextNoteLook_{};   // the gate's
    std::optional<Times>         toldOf_;           // the tree's files the error was said of
};

/// `kept` answers `image` what depends on which build the target runs: the file a download takes and what is on the
/// target behind it, the check at a session's start, the image's constants, the decode gate, the wait for a control
/// block, where an image that lives in RAM starts. The strings stay the caller's (KeptBuild::catalog). `kept` outlives what reads by `image`.
inline void answerFromKept(ImageSource& image,
                           KeptBuild&   kept) {
    image.hexFile      = [&kept] { return kept.toDownload(); };
    image.downloaded   = [&kept] { kept.downloaded(); };
    image.stillWaiting = [&kept](DirectMemoryRead const& read) { return kept.stillWaiting(read); };
    image.decodeGate   = [&kept](DirectMemoryRead const& read, LeaveCheck const& leave) {
        return kept.gate(read, leave);
    };
    image.onSessionStart = [&kept](DirectMemoryRead const& read, LeaveCheck const& leave) {
        kept.sessionStart(read, leave);
    };
    image.constants
      = [&kept](std::uint32_t address, std::size_t size) { return kept.constants(address, size); };
    if(kept.isRamImage()) {
        image.ramImage = [&kept] { return kept.ramImageStart(); };
    }
}

}   // namespace uc_log::printer
