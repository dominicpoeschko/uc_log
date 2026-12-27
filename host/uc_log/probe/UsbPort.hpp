#pragma once
// A Kvasir debug probe's USB device as the printer's side has it (uc_log/probe/Usb.hpp has the device): its two pairs
// of bulk endpoints, the requests that begin and end a session, and how it is found. UsbChannel.hpp makes the two
// channels of the client out of it. No type of the USB library in here: UsbLibusb.cpp is the one implementation on a
// PC (built where libusb-1.0 is found), UsbAbsent.cpp the one where it is not, the host tests have their own
// (tests/support/FakeUsbPort.hpp).
#include "uc_log/probe/Usb.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace uc_log::probe {

/// How a transfer or a request ended.
enum class UsbStatus : std::uint8_t {
    done,       // all of it, or an IN transfer the device ended with a short packet
    timedOut,   // the time was up first; what moved until then is counted
    stalled,   // the device halted the endpoint or refused the request; the hub in front of one that vanished, too
    gone,       // the device is not there any more: unplugged, reset, powered off
    overflow,   // an IN packet larger than the room left: a wrong buffer size on this side
    failed,   // anything else the library says; the port's describe() and the library's text tell more
};

struct UsbResult {
    std::size_t bytes{};
    UsbStatus   status{};
};

enum class UsbPipe : std::uint8_t { control, stream };

/// One probe's device, opened and both of its interfaces claimed. Each call is bounded by its `timeout` (at least 1
/// ms: none is "no time", not "for ever"). One thread a pipe at a time; the two pipes from two threads, request() from
/// any thread at the same time as transfers on them (the session's alive thread).
class UsbPort {
public:
    UsbPort()                          = default;
    UsbPort(UsbPort const&)            = delete;
    UsbPort& operator=(UsbPort const&) = delete;
    virtual ~UsbPort()                 = default;

    /// One OUT transfer of `bytes`.
    virtual UsbResult out(UsbPipe                    pipe,
                          std::span<std::byte const> bytes,
                          std::chrono::milliseconds  timeout) = 0;

    /// One IN transfer into `into`, a whole number of packets long (usb::packetSize). It ends with a short or a
    /// zero-length packet, or when `into` is full (USB 2.0 5.8.3), or at the timeout.
    virtual UsbResult in(UsbPipe                   pipe,
                         std::span<std::byte>      into,
                         std::chrono::milliseconds timeout) = 0;

    /// SET_INTERFACE (alternate setting 0) on the pipe's interface: both sides' data toggles back at DATA0 (USB 2.0
    /// specification 9.1.1.5), a halt of its endpoints ended (9.4.5).
    virtual UsbStatus resetPipe(UsbPipe pipe) = 0;

    /// A session request (Usb.hpp) to the control interface.
    virtual UsbStatus request(usb::Request request) = 0;

    /// The probe as a person finds it: its serial and where it is on the bus.
    [[nodiscard]] virtual std::string describe() const = 0;
};

/// A probe on USB as a listing has it.
struct UsbProbeInfo {
    std::uint32_t serial{};
    std::string   product{};
    std::string   where{};   // "bus 3 port 1.4"
};

/// Every Kvasir probe on USB: a device with the probe's ids whose interface 0 has the probe's protocol byte. Throws
/// std::runtime_error when USB cannot be looked at (no USB support built in, the library failing).
std::vector<UsbProbeInfo> listUsbProbes();

/// The probe with that serial number, or the one probe there is (nullopt); its interfaces claimed. Throws
/// std::runtime_error with what a person does about it: none there, several and none chosen, one another program
/// holds, no permission to open it, no USB support built in.
std::unique_ptr<UsbPort> openUsbPort(std::optional<std::uint32_t> serial);

/// Whether this build has a USB port (libusb-1.0 was found when it was configured).
bool usbBuiltIn();

}   // namespace uc_log::probe
