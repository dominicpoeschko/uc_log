#pragma once
// A Kvasir debug probe's two channels on USB (uc_log/probe/Usb.hpp has the device's side): one session of the probe,
// begun when the link is made and ended when both channels are gone, on a UsbPort (UsbPort.hpp). The channels are
// Client.hpp's, the same the client has on TCP: a write takes all of its bytes, a read returns what there is by its
// deadline, and a probe that is gone - the cable out, the probe's end of the session (its endpoints halted) - is a
// LinkError. The reader then makes the next transport, and with it the next session.
//
// The bounds: a read waits until its deadline (at least 1 ms: a read whose deadline is now still looks at what the
// probe has); a write ends at its deadline, and waits at most `writeTimeout` for the probe to take bytes - a probe that
// NAKs that long is stuck.
// While the session lasts, a thread of its own tells the probe the printer is there (Request::alive every
// usb::aliveEvery), whether the channels are used or not: a reader that holds the transport and makes no transfer for
// a while keeps its session, and one whose printer is gone ends on the probe.
// An IN transfer is read into a buffer of whole packets (`readBytes`): what does not fit the caller's span waits for
// the next read, and nothing is lost to an overflow. A transfer the time ended in the middle of hands over what it had.
#include "uc_log/printer/Clock.hpp"
#include "uc_log/probe/Client.hpp"
#include "uc_log/probe/Usb.hpp"
#include "uc_log/probe/UsbPort.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fmt/format.h>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uc_log::probe {

/// One session on one probe's device: what both channels share.
class UsbLink {
public:
    /// How long a write may wait for the probe to take bytes.
    static constexpr std::chrono::seconds writeTimeout{5};
    /// The room of one IN transfer: whole packets, enough for a stream that comes as fast as full speed carries it
    /// between two reads.
    static constexpr std::size_t readBytes{256 * usb::packetSize};
    static_assert(readBytes % usb::packetSize == 0);

    /// Begins the session: both interfaces reset, then the open (Usb.hpp), then the thread that says Request::alive.
    /// Throws LinkError when the probe does not take it.
    explicit UsbLink(std::unique_ptr<UsbPort> port) : port_{std::move(port)} {
        for(auto const pipe : {UsbPipe::stream, UsbPipe::control}) {
            check(port_->resetPipe(pipe), "its interface reset");
        }
        check(port_->request(usb::Request::open), "the session's open");
        alive_ = printer::Clock::Thread{[this](std::stop_token const& stop) { sayAlive(stop); }};
    }

    UsbLink(UsbLink const&)            = delete;
    UsbLink& operator=(UsbLink const&) = delete;

    /// Ends the session where the probe is still there to hear it (one that is gone has ended it): no Request::alive
    /// after the close.
    ~UsbLink() {
        alive_ = printer::Clock::Thread{};   // asked to stop and joined
        static_cast<void>(port_->request(usb::Request::close));
    }

    void write(UsbPipe                    pipe,
               std::span<std::byte const> bytes,
               printer::Clock::time_point deadline) {
        auto giveUp = printer::Clock::now() + writeTimeout;
        while(!bytes.empty()) {
            auto const left   = std::min(giveUp, deadline) - printer::Clock::now();
            auto const result = port_->out(pipe, bytes, waitOf(left));
            bytes             = bytes.subspan(std::min(result.bytes, bytes.size()));
            if(result.bytes != 0) { giveUp = printer::Clock::now() + writeTimeout; }
            if(result.status == UsbStatus::done || result.status == UsbStatus::timedOut) {
                if(bytes.empty()) { continue; }
                auto const now = printer::Clock::now();
                if(now >= giveUp) {
                    throw LinkError{fmt::format("{}: it took nothing for {} s",
                                                where(pipe),
                                                writeTimeout.count())};
                }
                if(now >= deadline) {
                    throw LinkError{fmt::format("{}: it took {} bytes not until the deadline",
                                                where(pipe),
                                                bytes.size())};
                }
                continue;
            }
            fail(pipe, result.status);
        }
    }

    std::size_t read(UsbPipe                    pipe,
                     std::span<std::byte>       out,
                     printer::Clock::time_point deadline) {
        auto& in = pipes_[index(pipe)];
        while(in.pending.empty()) {
            auto const result
              = port_->in(pipe, in.buffer, waitOf(deadline - printer::Clock::now()));
            in.pending.insert(in.pending.end(),
                              in.buffer.begin(),
                              in.buffer.begin() + static_cast<std::ptrdiff_t>(result.bytes));
            if(result.status != UsbStatus::done && result.status != UsbStatus::timedOut) {
                // what came before the end is the session's last word: handed out first, the end with the next read
                if(!in.pending.empty()) { break; }
                fail(pipe, result.status);
            }
            if(in.pending.empty() && printer::Clock::now() >= deadline) { return 0; }
        }
        auto const n = std::min(out.size(), in.pending.size());
        std::copy_n(in.pending.begin(), n, out.begin());
        in.pending.erase(in.pending.begin(), in.pending.begin() + static_cast<std::ptrdiff_t>(n));
        return n;
    }

    [[nodiscard]] std::string describe() const { return port_->describe(); }

private:
    struct In {
        std::vector<std::byte> buffer = std::vector<std::byte>(readBytes);
        std::vector<std::byte> pending{};
    };

    static constexpr std::size_t index(UsbPipe pipe) { return pipe == UsbPipe::control ? 0 : 1; }

    // a wait of no time would be one of no bound to the USB library (0: for ever)
    static std::chrono::milliseconds waitOf(printer::Clock::duration left) {
        return std::max(std::chrono::ceil<std::chrono::milliseconds>(left),
                        std::chrono::milliseconds{1});
    }

    // The alive thread: Request::alive every usb::aliveEvery until the session's end. Its result is not looked at: a
    // probe that is gone, or has ended the session, says so on the channels' next transfer.
    void sayAlive(std::stop_token const& stop) {
        std::unique_lock<std::mutex> lock{aliveMutex_};
        while(true) {
            aliveWake_.wait_for(lock, stop, usb::aliveEvery, [] { return false; });
            if(stop.stop_requested()) { return; }
            static_cast<void>(port_->request(usb::Request::alive));
        }
    }

    [[nodiscard]] std::string where(UsbPipe pipe) const {
        return fmt::format("{}, {} channel",
                           port_->describe(),
                           pipe == UsbPipe::control ? "control" : "stream");
    }

    [[noreturn]] void fail(UsbPipe   pipe,
                           UsbStatus status) const {
        switch(status) {
        case UsbStatus::stalled:
            // A STALL is not always the probe's word: a full-speed device that has vanished behind a high-speed hub is
            // reported as one too, by the hub, until it tells the disconnect (USB 2.0 specification 11.17.1: three
            // transaction errors come back "as a stall status"). A probe that is there takes Request::alive in a
            // session and without one.
            if(port_->request(usb::Request::alive) == UsbStatus::done) {
                throw LinkError{fmt::format("{}: the probe ended the session", where(pipe))};
            }
            [[fallthrough]];
        case UsbStatus::gone:
            throw LinkError{fmt::format("{}: the probe is gone (unplugged?)", where(pipe))};
        case UsbStatus::overflow:
            throw LinkError{fmt::format("{}: a packet larger than the room for it", where(pipe))};
        case UsbStatus::done:
        case UsbStatus::timedOut:
        case UsbStatus::failed:   break;
        }
        throw LinkError{fmt::format("{}: the transfer failed", where(pipe))};
    }

    void check(UsbStatus        status,
               std::string_view what) const {
        if(status == UsbStatus::done) { return; }
        throw LinkError{fmt::format("{}: {} failed ({})",
                                    port_->describe(),
                                    what,
                                    status == UsbStatus::stalled ? "refused"
                                    : status == UsbStatus::gone  ? "the probe is gone"
                                                                 : "no answer")};
    }

    std::unique_ptr<UsbPort>          port_;
    std::array<In, 2>                 pipes_{};
    std::mutex                        aliveMutex_{};
    printer::Clock::ConditionVariable aliveWake_{};
    printer::Clock::Thread            alive_{};   // last: it uses the members above
};

/// One of a session's two channels.
class UsbChannel final : public Channel {
public:
    UsbChannel(std::shared_ptr<UsbLink> link,
               UsbPipe                  pipe)
      : link_{std::move(link)}
      , pipe_{pipe} {}

    void write(std::span<std::byte const> bytes,
               printer::Clock::time_point deadline) override {
        link_->write(pipe_, bytes, deadline);
    }

    std::size_t read(std::span<std::byte>       out,
                     printer::Clock::time_point deadline) override {
        return link_->read(pipe_, out, deadline);
    }

private:
    std::shared_ptr<UsbLink> link_;
    UsbPipe                  pipe_;
};

/// A session's two channels; the session ends when both are gone.
struct UsbChannels {
    std::unique_ptr<Channel> control;
    std::unique_ptr<Channel> stream;
};

inline UsbChannels usbChannels(std::unique_ptr<UsbPort> port) {
    auto link = std::make_shared<UsbLink>(std::move(port));
    return UsbChannels{.control = std::make_unique<UsbChannel>(link, UsbPipe::control),
                       .stream  = std::make_unique<UsbChannel>(link, UsbPipe::stream)};
}

/// The probe a printer names by `probe` (--usb_probe) - its serial number as eight hexadecimal digits
/// (usb::serialText), or empty: the one there is - with a session begun on it.
inline UsbChannels openUsb(std::string const& probe) {
    std::optional<std::uint32_t> serial;
    if(!probe.empty()) {
        serial = usb::serialOf(probe);
        if(!serial) {
            throw LinkError{
              fmt::format("--usb_probe {:?}: a Kvasir probe on USB is named by its serial number, "
                          "eight hexadecimal digits",
                          probe)};
        }
    }
    try {
        return usbChannels(openUsbPort(serial));
    } catch(LinkError const&) { throw; } catch(std::exception const& e) {
        throw LinkError{e.what()};
    }
}

}   // namespace uc_log::probe
