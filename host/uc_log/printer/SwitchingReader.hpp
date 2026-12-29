#pragma once

// The printer's reader in front of its two backends: one of them reads at a time - the J-Link's or the Kvasir debug
// probe's (Readers.hpp) -, and a connection to a probe of the other kind changes over while the window, the log and the
// control socket stay.
//
// A change, on a thread of its own (the window never waits for it):
// 1. from the request on nobody new gets into the old reader: what is asked of the target is refused with a sentence;
// 2. who waits in it for a flash, a reset or a memory access comes back;
// 3. the old reader ends for good (BackendReader::leave) and is destroyed;
// 4. the new one is made. It connects as every reader does: a probe that is not there is tried again and again, and
//    another connection may be asked for meanwhile.
// The last connection asked for counts, also one asked for during a change. Another probe of the same kind is the
// reader's own to change to; 1 and 2 hold for it too: what was asked for one board is never done on the next one.
//
// The probes of both kinds are listed whichever backend is in use, on a second thread. SEGGER's DLL answers one thread
// at a time: while a J-Link reader lives it lists the J-Links itself, and none is made while this thread does.

#include "uc_log/detail/Lifetimebound.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/MessageLog.hpp"
#include "uc_log/printer/ProbeInUse.hpp"
#include "uc_log/printer/ReaderPort.hpp"
#include "uc_log/printer/TargetOp.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <fmt/format.h>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace uc_log::printer {

class SwitchingReader final : public ReaderPort {
public:
    struct Parts {
        /// A reader for that connection, `resetType` its ordinary resets' (ReaderOptions::resetType). Called with no
        /// other reader alive: what a backend needs of the printer's other parts is set up here.
        std::function<std::unique_ptr<BackendReader>(ConnectionSettings const& connection,
                                                     std::uint8_t              resetType)>
          make;
        /// Why the printer cannot use that backend; empty: it can. From any thread.
        std::function<std::string(Backend)> refused;
        /// On the listing thread: the J-Links (only while no J-Link reader lives), the Kvasir probes.
        std::function<ProbeList()> listJLinks;
        std::function<ProbeList()> listKvasir;
    };

    /// The connection the reader is told to make, and its probe (nullopt before the first one): one look, so that they
    /// fit. During a change it is the old one until that reader is gone.
    struct InUse {
        ConnectionSettings        connection{};
        std::uint32_t             changes{};   // how often it became another one since the start
        std::optional<ProbeInUse> probe{};
    };

    /// How long a change waits before it tries again to make a reader that could not be made.
    static constexpr std::chrono::milliseconds makeAgain{1000};

    SwitchingReader(Parts                     parts,
                    MessageLog& messages      UC_LOG_LIFETIMEBOUND,
                    ConnectionSettings const& first)
      : parts_{std::move(parts)}
      , messages_{messages}
      , connection_{first}
      , jlinkTaken_{first.backend == Backend::jlink}
      , reader_{parts_.make(first,
                            resetType_)}
      , ramImage_{reader_->isRamImage()} {}

    SwitchingReader(SwitchingReader const&)            = delete;
    SwitchingReader& operator=(SwitchingReader const&) = delete;

    ~SwitchingReader() override {
        {
            std::scoped_lock<std::mutex> const lock{mutex_};
            ending_ = true;
        }
        changed_.notify_all();
        switcher_ = Clock::Thread{};
        reader_
          .reset();   // nobody else's any more; a search that still runs is waited for behind it
    }

    [[nodiscard]] InUse inUse() const {
        std::scoped_lock<std::mutex> const lock{mutex_};
        return {.connection = connection_,
                .changes    = changes_,
                .probe      = reader_ ? reader_->probeInUse() : std::nullopt};
    }

    Result accessTarget(std::span<TargetOp const> ops,
                        std::chrono::milliseconds timeout) override {
        Visit const visit{*this};
        if(!visit) { return std::unexpected{std::string{changing}}; }
        auto result = visit->accessTarget(ops, timeout);
        if(result) {
            for(auto const& op : ops) {
                if(auto const* const set = std::get_if<target_op::SetResetType>(&op)) {
                    std::scoped_lock<std::mutex> const lock{mutex_};
                    resetType_ = set->type;
                }
            }
        }
        return result;
    }

    std::expected<void,
                  std::string>
    flashAndWait(std::chrono::milliseconds    timeout,
                 std::function<bool()> const& cancelled) override {
        return waitIn(
          [&](ReaderPort& r, std::function<bool()> const& leave) {
              return r.flashAndWait(timeout, leave);
          },
          cancelled);
    }

    std::expected<void,
                  std::string>
    resetAndWait(std::chrono::milliseconds    timeout,
                 std::function<bool()> const& cancelled,
                 bool                         line) override {
        return waitIn(
          [&](ReaderPort& r, std::function<bool()> const& leave) {
              return r.resetAndWait(timeout, leave, line);
          },
          cancelled);
    }

    [[nodiscard]] bool isRamImage() const override { return ramImage_; }

    [[nodiscard]] std::uint64_t rttBytes() const override {
        std::scoped_lock<std::mutex> const lock{mutex_};
        return before_.rttBytes + (reader_ ? reader_->rttBytes() : 0);
    }

    [[nodiscard]] bool waitsByItself() const override {
        std::scoped_lock<std::mutex> const lock{mutex_};
        return reader_ && reader_->waitsByItself();
    }

    [[nodiscard]] std::string_view toolName() const override {
        std::scoped_lock<std::mutex> const lock{mutex_};
        return nameOf(connection_.backend);
    }

    [[nodiscard]] std::optional<ProbeInUse> probeInUse() const override { return inUse().probe; }

    [[nodiscard]] LinkStatus linkStatus() const override {
        std::scoped_lock<std::mutex> const lock{mutex_};
        return reader_ ? reader_->linkStatus() : LinkStatus{};
    }

    [[nodiscard]] bool isHalted() const override {
        std::scoped_lock<std::mutex> const lock{mutex_};
        return reader_ && reader_->isHalted();
    }

    [[nodiscard]] bool isFlashing() const override {
        std::scoped_lock<std::mutex> const lock{mutex_};
        return reader_ && reader_->isFlashing();
    }

    [[nodiscard]] std::uint64_t sessionCount() const override {
        std::scoped_lock<std::mutex> const lock{mutex_};
        return before_.sessions + (reader_ ? reader_->sessionCount() : 0);
    }

    void flash() override {
        ask("not flashed", [](ReaderPort& r) { r.flash(); });
    }

    void resetTarget() override {
        ask("not reset", [](ReaderPort& r) { r.resetTarget(); });
    }

    void resetJLink() override {
        ask("the probe is not reset", [](ReaderPort& r) { r.resetJLink(); });
    }

    void refreshProbes(ProbeKinds kinds) override {
        {
            std::scoped_lock<std::mutex> const lock{mutex_};
            kvasirAsked_ = true;
            if(kinds == ProbeKinds::all) {
                sayKvasir_ = true;
                askJLinks();
            }
        }
        changed_.notify_all();
    }

    [[nodiscard]] ProbeList getProbes() const override {
        std::scoped_lock<std::mutex> const lock{mutex_};
        auto                               out = jlinksNow();
        out.probes.append_range(kvasirs_.probes);
        out.notes.append_range(kvasirs_.notes);
        return out;
    }

    [[nodiscard]] std::uint64_t getProbesVersion() const override {
        std::scoped_lock<std::mutex> const lock{mutex_};
        return before_.probesVersion + (reader_ ? reader_->getProbesVersion() : 0);
    }

    [[nodiscard]] std::string backendRefused(Backend backend) const override {
        return parts_.refused(backend);
    }

    void setConnection(ConnectionSettings settings) override {
        if(auto const why = parts_.refused(settings.backend); !why.empty()) {
            messages_.toolError(fmt::format("the connection stays as it is: {}", why));
            return;
        }
        {
            std::scoped_lock<std::mutex> const lock{mutex_};
            wanted_ = std::move(settings);
            leave_  = true;
        }
        changed_.notify_all();
    }

    void setNoLogTimeout(std::uint32_t seconds) override {
        std::scoped_lock<std::mutex> const lock{mutex_};
        noLogTimeout_ = seconds;
        if(reader_) { reader_->setNoLogTimeout(seconds); }
    }

private:
    static constexpr std::string_view changing{
      "the printer changes to another debug probe: ask again once it is connected"};

    // What waits in the reader (it is not destroyed meanwhile); none while a change is on its way.
    class Visit {
    public:
        explicit Visit(SwitchingReader& owner UC_LOG_LIFETIMEBOUND) : owner_{owner} {
            std::scoped_lock<std::mutex> const lock{owner_.mutex_};
            if(owner_.wanted_ || !owner_.reader_) { return; }
            reader_ = owner_.reader_.get();
            ++owner_.visitors_;
        }

        Visit(Visit const&)            = delete;
        Visit& operator=(Visit const&) = delete;

        ~Visit() {
            if(reader_ == nullptr) { return; }
            {
                std::scoped_lock<std::mutex> const lock{owner_.mutex_};
                --owner_.visitors_;
            }
            owner_.changed_.notify_all();
        }

        explicit operator bool() const { return reader_ != nullptr; }

        ReaderPort* operator->() const { return reader_; }

        ReaderPort& operator*() const { return *reader_; }

    private:
        SwitchingReader& owner_;
        ReaderPort*      reader_{};
    };

    // A flash or a reset waited for: given up as soon as a change is asked for.
    template<typename Request>
    std::expected<void,
                  std::string>
    waitIn(Request const&               request,
           std::function<bool()> const& cancelled) {
        Visit const visit{*this};
        if(!visit) { return std::unexpected{std::string{changing}}; }
        auto done
          = request(*visit, [this, &cancelled] { return leave_ || (cancelled && cancelled()); });
        if(!done && leave_) {
            return std::unexpected{
              fmt::format("the printer changes to another debug probe: {}", done.error())};
        }
        return done;
    }

    // A request nobody waits for.
    template<typename Request>
    void ask(std::string_view refused,
             Request const&   request) {
        {
            std::scoped_lock<std::mutex> const lock{mutex_};
            if(reader_ && !wanted_) {
                request(*reader_);
                return;
            }
        }
        messages_.toolError(fmt::format("{}: {}", refused, changing));
    }

    // ---- under mutex_ ----------------------------------------------------------------------------

    // the J-Links as the reader listed them last, else as they were known before it
    [[nodiscard]] ProbeList jlinksNow() const {
        return reader_ && connection_.backend == Backend::jlink && reader_->getProbesVersion() != 0
               ? reader_->getProbes()
               : jlinks_;
    }

    // the J-Link reader lists them itself; without one the listing thread, once it finds jlinksAsked_
    void askJLinks() {
        jlinksAsked_ = true;
        if(reader_ && connection_.backend == Backend::jlink) {
            askedAt_ = reader_->getProbesVersion();
            reader_->refreshProbes(ProbeKinds::all);
        }
    }

    // what the reader that goes counted and found stays
    void keepOf(ReaderPort const& gone) {
        if(connection_.backend == Backend::jlink) {
            jlinks_ = jlinksNow();
            // a list asked for that it did not get to is the listing thread's (or the next reader's)
            jlinksAsked_ = jlinksAsked_ && gone.getProbesVersion() == askedAt_;
        }
        before_.sessions += gone.sessionCount();
        before_.rttBytes += gone.rttBytes();
        before_.probesVersion += gone.getProbesVersion();
    }

    void nowOn(ConnectionSettings const& settings) {
        if(settings == connection_) { return; }
        connection_ = settings;
        ++changes_;
    }

    // ---- the thread that changes over ------------------------------------------------------------

    void changeOver() {
        std::unique_lock<std::mutex> lock{mutex_};
        while(true) {
            changed_.wait(lock, [this] { return ending_ || (wanted_ && visitors_ == 0); });
            if(ending_) { return; }
            if(!wanted_) { continue; }
            if(reader_ && wanted_->backend == connection_.backend) {
                // the reader's own to do (or back to it, before it was left)
                nowOn(*wanted_);
                wanted_.reset();
                reader_->setConnection(connection_);
                leave_ = false;
                continue;
            }
            if(reader_) {
                endReader(lock);
                continue;   // another connection may be asked for by now, or the printer's end
            }
            if(wanted_->backend == Backend::jlink && jlinksListing_) {
                changed_.wait(lock, [this] { return ending_ || !jlinksListing_; });
                continue;
            }
            startReader(lock);
        }
    }

    // reader_ stays in its place while it ends: the window shows its last lines, a flash that is not over
    void endReader(std::unique_lock<std::mutex>& lock) {
        auto* const old = reader_.get();
        lock.unlock();
        messages_.tool(fmt::format("leaving the {}", old->toolName()));
        old->leave();
        lock.lock();
        keepOf(*reader_);
        auto gone = std::move(reader_);
        // (what is in use next: nothing names the old probe any more)
        auto const left = connection_.backend;
        if(wanted_) { nowOn(*wanted_); }
        lock.unlock();
        gone.reset();
        lock.lock();
        if(left == Backend::jlink) { jlinkTaken_ = false; }
        changed_.notify_all();
    }

    void startReader(std::unique_lock<std::mutex>& lock) {
        if(!wanted_) { return; }
        auto const to        = *wanted_;
        auto const resetType = resetType_;
        nowOn(to);
        jlinkTaken_ = to.backend == Backend::jlink;
        wanted_.reset();
        lock.unlock();
        std::unique_ptr<BackendReader> made;
        std::string                    why;
        try {
            made = parts_.make(to, resetType);
        } catch(std::exception const& e) { why = e.what(); }
        if(!made) {
            messages_.toolError(fmt::format("no reader for the {}: {} - tried again",
                                            nameOf(to.backend),
                                            why.empty() ? "none was made" : why));
        }
        lock.lock();
        if(!made) {
            jlinkTaken_ = false;
            changed_.notify_all();
            changed_.wait_for(lock, makeAgain, [this] { return ending_ || wanted_.has_value(); });
            if(!wanted_) { wanted_ = to; }
            return;
        }
        reader_ = std::move(made);
        if(noLogTimeout_) { reader_->setNoLogTimeout(*noLogTimeout_); }
        if(connection_.backend == Backend::jlink && jlinksAsked_) { askJLinks(); }
        // (a connection asked for while it was made: the next turn's)
        if(!wanted_) { leave_ = false; }
    }

    // ---- the thread that lists the probes --------------------------------------------------------

    void listProbes() {
        std::unique_lock<std::mutex> lock{mutex_};
        while(true) {
            changed_.wait(lock, [this] {
                return ending_ || kvasirAsked_ || (jlinksAsked_ && !jlinkTaken_);
            });
            if(ending_) { return; }
            if(std::exchange(kvasirAsked_, false)) {
                bool const say = std::exchange(sayKvasir_, false);
                lock.unlock();
                auto found = listed(Backend::probe, parts_.listKvasir, say);
                // in one order, not in that of the answers: a row stays where it is under the mouse
                std::ranges::sort(found.probes, {}, [](Probe const& p) {
                    return std::tuple{!p.onUsb, p.serialNumber, p.nickName};
                });
                lock.lock();
                kvasirs_ = std::move(found);
                ++before_.probesVersion;
            }
            if(!ending_ && jlinksAsked_ && !jlinkTaken_) {
                jlinksAsked_   = false;
                jlinksListing_ = true;
                lock.unlock();
                auto found = listed(Backend::jlink, parts_.listJLinks, true);
                lock.lock();
                jlinksListing_ = false;
                jlinks_        = std::move(found);
                ++before_.probesVersion;
                changed_.notify_all();
            }
        }
    }

    // `say`: a person asked for the list; the page's own look every few seconds says nothing
    ProbeList listed(Backend                           kind,
                     std::function<ProbeList()> const& list,
                     bool                              say) {
        ProbeList found;
        try {
            found = list();
        } catch(std::exception const& e) {
            found.notes.push_back(
              fmt::format("listing the {}s failed: {}", nameOf(kind), e.what()));
        }
        if(say) {
            for(auto const& note : found.notes) { messages_.toolError(note); }
            messages_.tool(fmt::format("found {} {}{}",
                                       found.probes.size(),
                                       nameOf(kind),
                                       found.probes.size() == 1 ? "" : "s"));
        }
        return found;
    }

    // Counted by the readers that are gone, so that no count goes back; and the lists made here.
    struct Before {
        std::uint64_t sessions{};
        std::uint64_t rttBytes{};
        std::uint64_t probesVersion{};
    };

    Parts const              parts_;
    MessageLog&              messages_;
    mutable std::mutex       mutex_;
    Clock::ConditionVariable changed_;
    std::atomic<bool> leave_{};   // a change is asked for: who waits in the reader comes back
    // everything below: mutex_
    std::uint8_t                      resetType_{0};
    std::optional<std::uint32_t>      noLogTimeout_{};   // set by a person
    ConnectionSettings                connection_;       // the reader's, the last one it was told
    std::uint32_t                     changes_{};
    std::optional<ConnectionSettings> wanted_{};
    unsigned                          visitors_{};
    bool                              ending_{};
    bool                              jlinkTaken_;        // a J-Link reader lives, is made, or ends
    bool                              jlinksListing_{};   // the listing thread is in SEGGER's DLL
    bool                              jlinksAsked_{};
    std::uint64_t                     askedAt_{};   // jlinksAsked_ of a reader: its version then
    bool                              kvasirAsked_{};
    bool                              sayKvasir_{};
    ProbeList                         jlinks_{};
    ProbeList                         kvasirs_{};
    Before                            before_{};
    std::unique_ptr<BackendReader>    reader_;
    bool const                        ramImage_;
    // last: they start once everything they use is there
    Clock::Thread lister_{[this] { listProbes(); }};
    Clock::Thread switcher_{[this] { changeOver(); }};
};

}   // namespace uc_log::printer
