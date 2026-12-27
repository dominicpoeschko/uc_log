#pragma once

// A Kvasir debug probe's USB device for the host tests, as a host's USB library sees one (uc_log/probe/UsbPort.hpp):
// in front of a FakeProbe, whose channels the device's two interfaces carry. No USB anywhere: what the bus does to the
// bytes is played here, and every wait is on the printer's clock (a test's virtual time).
//
//   - Packets of at most 64 bytes (usb::packetSize) both ways: what the host writes reaches the probe a packet at a
//     time, a frame across many of them; what the probe has for the host leaves in packets.
//   - An IN transfer ends (USB 2.0 specification 5.8.3) with a short packet - a zero-length one after a full one -
//     when the device has nothing more just then (what the probe's firmware does, flush()), or when the host's buffer
//     is full. With `endsTransfers` off it does not: the transfer goes on until the host's time is up, and what moved
//     until then counts.
//   - A packet that does not fit the room left of the host's buffer is an overflow, its bytes lost: a host that reads
//     into a buffer of no whole number of packets finds out.
//   - `stalled`: every transfer on that pipe ends with a STALL (the probe ended the session) until the host resets the
//     pipe. `gone`: the device is unplugged - every call says so. `vanished`: it is, and the high-speed hub it was on
//     has not told that yet - every transfer and request ends with a STALL (UsbChannel.hpp, fail). `nakOut`: the
//     probe takes nothing more from the host (its queue is full): an OUT transfer waits for its time.
//   - The session: Request::open makes a new client of the FakeProbe (its two channels), Request::close and the
//     port's end drop it. Without an open the endpoints carry nothing. `refuseOpen`: what the probe's firmware does
//     when it has no session free - the open is taken, nothing comes, and after its wait (`refusedAfter`) both
//     interfaces are halted. Request::alive is counted, with the longest gap between two (and from the open); it
//     comes from the session's own thread, beside a reader's transfers, so what it writes is behind a mutex.
// The test keeps the Device; the port it hands to the code under test shares it.
#include "support/FakeProbe.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/probe/Client.hpp"
#include "uc_log/probe/Usb.hpp"
#include "uc_log/probe/UsbPort.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace uc_log_test_probe {

class FakeUsbPort final : public uc_log::probe::UsbPort {
public:
    using Clock     = uc_log::printer::Clock;
    using UsbPipe   = uc_log::probe::UsbPipe;
    using UsbResult = uc_log::probe::UsbResult;
    using UsbStatus = uc_log::probe::UsbStatus;

    static constexpr std::size_t packet{uc_log::probe::usb::packetSize};
    /// How often a waiting transfer looks again whether the probe has something.
    static constexpr std::chrono::milliseconds look{1};

    struct Device {
        explicit Device(FakeProbe& behind UC_LOG_LIFETIMEBOUND) : probe{behind} {}

        FakeProbe& probe;

        // ---- what a test sets
        std::array<bool, 2> stalled{};
        std::atomic<bool>
          gone{};   // a test's thread pulls the cable while a reader's uses the port
        std::atomic<bool> vanished{};
        bool              nakOut{};
        /// How long the probe takes for each OUT packet: a slow probe that still takes bytes. A packet it NAKs past the
        /// end of a transfer is the next transfer's first, the time it waited already counting (as on the bus: the
        /// host sends it again until the probe ACKs it).
        Clock::duration outPacketTime{};
        Clock::duration outPacketWaited{};
        bool            endsTransfers{true};
        bool            refuseOpen{};
        /// How long a refused open waits before its halt: the firmware's UsbChannels::openWait.
        Clock::duration refusedAfter{std::chrono::seconds{1}};
        /// Unplugged once this many bytes more have gone out to the probe: the cable pulled in the middle of a write.
        std::optional<std::size_t> unplugAfter{};

        // ---- what a test reads
        // counted where a reader's thread runs the port and a test's looks
        std::atomic<int> opens{};
        std::atomic<int> closes{};
        std::atomic<int> alives{};

        /// The longest time without Request::alive in a session so far: between two, from its open to the first, from
        /// the last to its end.
        [[nodiscard]] Clock::duration longestUnheard() {
            std::scoped_lock<std::mutex> const lock{heardMutex};
            return longestUnheard_;
        }

        void forgetUnheard() {
            std::scoped_lock<std::mutex> const lock{heardMutex};
            longestUnheard_ = {};
        }

        std::optional<Clock::time_point> refusedAt{};
        std::array<int, 2>               resets{};
        std::size_t                      largestOutPacket{};
        std::size_t                      fullOutPackets{};
        std::size_t                      zeroLengthPackets{};
        std::size_t                      outTransfers{};
        std::size_t                      inTransfers{};
        /// Transfers asked with no time: libusb waits for ever on a timeout of 0, so every one is a bug.
        std::size_t              unboundedWaits{};
        std::vector<std::size_t> inTransferSizes{};

        // ---- the session
        std::array<std::unique_ptr<uc_log::probe::Channel>, 2> channels{};
        std::array<std::deque<std::byte>, 2>                   toHost{};
        bool                                                   sessionEnded{};

        [[nodiscard]] bool inSession() const { return channels[0] != nullptr; }

        void heard() {
            std::scoped_lock<std::mutex> const lock{heardMutex};
            longestUnheard_ = std::max(longestUnheard_, Clock::now() - heardAt_);
            heardAt_        = Clock::now();
        }

        void heardFirst() {
            std::scoped_lock<std::mutex> const lock{heardMutex};
            heardAt_ = Clock::now();
        }

        std::mutex        heardMutex;
        Clock::duration   longestUnheard_{};
        Clock::time_point heardAt_{};

        void endSession() {
            if(inSession()) { heard(); }
            channels  = {};
            toHost    = {};
            refusedAt = std::nullopt;
        }

        // a refused open's halt, once its wait is over
        void refuse() {
            if(refusedAt && Clock::now() >= *refusedAt) { stalled = {true, true}; }
        }

        // what the probe has for the host on `pipe`, taken out of its channel
        void gather(std::size_t pipe) {
            auto& channel = channels[pipe];
            if(!channel) { return; }
            std::array<std::byte, 512> bytes{};
            try {
                for(auto n = channel->read(bytes, Clock::now()); n != 0;
                    n      = channel->read(bytes, Clock::now()))
                {
                    auto const came = std::span{bytes}.first(n);
                    toHost[pipe].insert(toHost[pipe].end(), came.begin(), came.end());
                }
            } catch(uc_log::probe::LinkError const&) {
                // the probe ended the connection: its firmware halts both interfaces
                stalled = {true, true};
            }
        }
    };

    explicit FakeUsbPort(std::shared_ptr<Device> device) : device_{std::move(device)} {}

    ~FakeUsbPort() override { device_->endSession(); }

    FakeUsbPort(FakeUsbPort const&)            = delete;
    FakeUsbPort& operator=(FakeUsbPort const&) = delete;

    UsbResult out(UsbPipe                    pipe,
                  std::span<std::byte const> bytes,
                  std::chrono::milliseconds  timeout) override {
        auto& d = *device_;
        d.refuse();
        if(auto const status = blocked(pipe)) { return UsbResult{.bytes = 0, .status = *status}; }
        ++d.outTransfers;
        d.unboundedWaits += timeout <= std::chrono::milliseconds{0} ? 1U : 0U;
        auto const  giveUp = Clock::now() + timeout;
        std::size_t sent{};
        while(sent != bytes.size()) {
            if(d.nakOut || !d.inSession()) {
                if(Clock::now() >= giveUp) {
                    return UsbResult{.bytes = sent, .status = UsbStatus::timedOut};
                }
                Clock::sleep_for(std::min<Clock::duration>(look, giveUp - Clock::now()));
                d.refuse();
                if(auto const status = blocked(pipe)) {
                    return UsbResult{.bytes = sent, .status = *status};
                }
                continue;
            }
            if(d.outPacketTime != Clock::duration{}) {
                auto const need = d.outPacketTime - d.outPacketWaited;
                if(Clock::now() + need > giveUp) {
                    d.outPacketWaited += giveUp - Clock::now();
                    Clock::sleep_for(giveUp - Clock::now());
                    return UsbResult{.bytes = sent, .status = UsbStatus::timedOut};
                }
                Clock::sleep_for(need);
                d.outPacketWaited = {};
            }
            auto const piece   = bytes.subspan(sent, std::min(packet, bytes.size() - sent));
            d.largestOutPacket = std::max(d.largestOutPacket, piece.size());
            d.fullOutPackets += piece.size() == packet ? 1U : 0U;
            try {
                d.channels[index(pipe)]->write(piece, giveUp);
            } catch(uc_log::probe::LinkError const&) {
                d.stalled = {true, true};
                return UsbResult{.bytes = sent, .status = UsbStatus::stalled};
            }
            sent += piece.size();
            if(d.unplugAfter) {
                *d.unplugAfter -= std::min(*d.unplugAfter, piece.size());
                if(*d.unplugAfter == 0) {
                    d.unplugAfter.reset();
                    d.gone = true;
                    return UsbResult{.bytes = sent, .status = UsbStatus::gone};
                }
            }
        }
        return UsbResult{.bytes = sent, .status = UsbStatus::done};
    }

    UsbResult in(UsbPipe                   pipe,
                 std::span<std::byte>      into,
                 std::chrono::milliseconds timeout) override {
        auto& d = *device_;
        ++d.inTransfers;
        d.unboundedWaits += timeout <= std::chrono::milliseconds{0} ? 1U : 0U;
        auto const  giveUp = Clock::now() + timeout;
        auto&       queue  = d.toHost[index(pipe)];
        std::size_t got{};
        bool        any{};   // a packet came in this transfer
        while(true) {
            d.refuse();
            d.gather(index(pipe));
            // a halt comes after what the probe wrote before it: its firmware halts once its IN side is drained
            if(auto const status = blocked(pipe);
               status && (queue.empty() || *status == UsbStatus::gone))
            {
                return finish(got, *status);
            }
            if(!queue.empty()) {
                auto const size = std::min(packet, queue.size());
                if(size > into.size() - got) {
                    queue.erase(queue.begin(), queue.begin() + static_cast<std::ptrdiff_t>(size));
                    return finish(got, UsbStatus::overflow);
                }
                std::copy_n(queue.begin(), size, into.begin() + static_cast<std::ptrdiff_t>(got));
                queue.erase(queue.begin(), queue.begin() + static_cast<std::ptrdiff_t>(size));
                got += size;
                any = true;
                if(size < packet || got == into.size()) { return finish(got, UsbStatus::done); }
                continue;
            }
            // nothing more just now: the firmware ends a transfer with a zero-length packet after a full one
            if(any && d.endsTransfers) {
                ++d.zeroLengthPackets;
                return finish(got, UsbStatus::done);
            }
            if(Clock::now() >= giveUp) { return finish(got, UsbStatus::timedOut); }
            Clock::sleep_for(std::min<Clock::duration>(look, giveUp - Clock::now()));
        }
    }

    UsbStatus resetPipe(UsbPipe pipe) override {
        auto& d = *device_;
        if(d.gone) { return UsbStatus::gone; }
        ++d.resets[index(pipe)];
        d.stalled[index(pipe)] = false;
        return UsbStatus::done;
    }

    UsbStatus request(uc_log::probe::usb::Request request) override {
        auto& d = *device_;
        if(d.gone) { return UsbStatus::gone; }
        if(d.vanished) { return UsbStatus::stalled; }
        using uc_log::probe::usb::Request;
        switch(request) {
        case Request::open:
            ++d.opens;
            d.endSession();
            d.heardFirst();
            if(d.refuseOpen) {
                d.refusedAt = Clock::now() + d.refusedAfter;
            } else {
                d.channels = {d.probe.control(), d.probe.stream()};
            }
            break;
        case Request::close:
            ++d.closes;
            d.endSession();
            break;
        case Request::alive:
            ++d.alives;
            if(d.inSession()) { d.heard(); }
            break;
        }
        return UsbStatus::done;
    }

    [[nodiscard]] std::string describe() const override {
        return "fake Kvasir probe 00C0FFEE on USB";
    }

private:
    static constexpr std::size_t index(UsbPipe pipe) { return pipe == UsbPipe::control ? 0 : 1; }

    [[nodiscard]] std::optional<UsbStatus> blocked(UsbPipe pipe) const {
        if(device_->gone) { return UsbStatus::gone; }
        if(device_->vanished || device_->stalled[index(pipe)]) { return UsbStatus::stalled; }
        return std::nullopt;
    }

    UsbResult finish(std::size_t bytes,
                     UsbStatus   status) {
        device_->inTransferSizes.push_back(bytes);
        return UsbResult{.bytes = bytes, .status = status};
    }

    std::shared_ptr<Device> device_;
};

}   // namespace uc_log_test_probe
