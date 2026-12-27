#pragma once
// A Kvasir debug probe on USB: what the probe's firmware and the printer both need to know of its USB interface. The
// messages are Wire.hpp's, the same as on the network; this is only how the two channels lie on the bus. Standard
// library only: the firmware includes it too.
//
//   interface 0  the control channel: vendor class, bInterfaceProtocol `controlProtocol`, bulk OUT 0x01 and IN 0x81
//   interface 1  the stream channel:  vendor class, bInterfaceProtocol `streamProtocol`,  bulk OUT 0x02 and IN 0x82
//   interface 2  CMSIS-DAP v2 for a debugger on the PC (OpenOCD, probe-rs, pyOCD): vendor class, subclass and protocol
//                0, bulk OUT 0x03 then IN 0x83, its string "... CMSIS-DAP" - not the printer's; a debugger claims it
//                beside a printer's two, and the probe neither halts it nor restarts its toggles (the debuggers never
//                clear a halt), each response one packet of 64 bytes at most
//
// Two pairs of endpoints, so that a stream the host does not read as fast as the probe tells never holds up an answer.
// Each endpoint carries a byte stream: a transfer of the device ends with a short packet - a zero-length one where
// the last was full - whenever the probe has nothing more for the host just then, so a host's read returns with what
// there is (a bulk transfer is complete when it moved what the host asked for, or with a packet shorter than
// wMaxPacketSize or of zero length: USB 2.0 specification 5.8.3); a frame of Wire.hpp may lie across any number of
// transfers and packets, and a transfer may end inside one.
//
// A session. USB has no connection the way TCP has one: the host begins and ends a session with two vendor requests
// to interface 0 (`Request`, no data stage).
//   - Begin: SET_INTERFACE (alternate setting 0) on interface 1 and on interface 0 - the data toggles of all four
//     endpoints on both sides back to DATA0 (USB 2.0 9.1.1.5: "changing an alternate setting causes ... the data
//     toggle of any endpoint using data toggles to the value DATA0") and every halt cleared (9.4.5: the Halt feature
//     "is reset to zero after either a SetConfiguration() or SetInterface() request") - then `Request::open`. With it
//     the probe drops whatever the session before left in the endpoints both ways; the preambles of Wire.hpp follow on
//     both channels.
//   - While it lasts the host sends `Request::alive` at least every `aliveEvery`: a host that is gone without a word
//     (its program killed, the cable still in - releasing an interface puts nothing on the bus) is heard from no more,
//     and the probe ends the session after `aliveLost`, as a TCP connection ends when its peer is gone.
//   - End: `Request::close`, or anything that resets the device's state: a bus reset, a new SET_CONFIGURATION, a
//     suspend (the cable is out, or the host sleeps), a new `Request::open`.
//   - The probe ends a session by halting the endpoints of both interfaces once what it had for the host has gone
//     out: the host's transfers end with a STALL from then on - its end of a TCP connection. The next session's
//     SET_INTERFACE clears the halts.
// The probe is found by its vendor and product id and by the protocol byte of interface 0; its serial number string
// is `serialText` of the number the probe's Welcome carries (Wire.hpp), the same on every transport.
//
// Not part of the schema hash: a probe and a printer that disagree on what is here do not find each other on USB, or
// their session does not begin.
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace uc_log::probe::usb {

// Placeholders: the Raspberry Pi vendor id, and a product id other Kvasir vendor bulk devices use as well (class 255,
// no driver binds to it). No product id of its own is assigned to the probe yet; not checked against a list of the
// vendor's product ids. A probe is told from another device with these ids by the protocol byte of its interface 0.
inline constexpr std::uint16_t vendorId{0x2e8a};
inline constexpr std::uint16_t productId{0x0009};

inline constexpr std::uint8_t controlInterface{0};
inline constexpr std::uint8_t streamInterface{1};
/// bInterfaceProtocol of the two vendor interfaces: 'K' and 'k'. No other Kvasir vendor interface uses either
/// (SimpleBulk's 2 and 4, the reset interface's 1, a vendor log interface's 0x4C).
inline constexpr std::uint8_t controlProtocol{0x4B};
inline constexpr std::uint8_t streamProtocol{0x6B};
/// Endpoint numbers: OUT n and IN 0x80 | n.
inline constexpr std::uint8_t controlEndpoint{1};
inline constexpr std::uint8_t streamEndpoint{2};
/// The CMSIS-DAP interface: not opened by a printer, here so that both sides agree where it lies.
inline constexpr std::uint8_t dapInterface{2};
inline constexpr std::uint8_t dapEndpoint{3};

/// The largest packet of a full-speed bulk endpoint: what every transfer is made of, and what a host's read must be a
/// whole number of (a packet that does not fit the room left of a read is an overflow on the host, its bytes lost).
/// USB 2.0 specification 5.8.3 ("only 8, 16, 32, or 64 bytes for full-speed endpoints"), and RP2350 datasheet 12.7.3.7
/// ("For other packet types, the maximum size is 64 bytes per buffer") for the probe's controller.
inline constexpr std::size_t packetSize{64};

/// bInterfaceClass of a vendor-specific interface (USB 2.0 specification 9.6.5: "If this field is set to FFH, the
/// interface class is vendor-specific").
inline constexpr std::uint8_t vendorClass{0xFF};

/// One interface setting of a configuration descriptor (USB 2.0 Table 9-12), as far as a printer looks at it when it searches for a probe.
struct InterfaceSeen {
    std::uint8_t number{};
    std::uint8_t interfaceClass{};
    std::uint8_t protocol{};
};

/// A Kvasir probe: its vendor and product id, and an interface 0 of the vendor class with the control channel's
/// protocol byte among the settings of its configuration.
constexpr bool isProbe(std::uint16_t                  idVendor,
                       std::uint16_t                  idProduct,
                       std::span<InterfaceSeen const> interfaces) {
    if(idVendor != vendorId || idProduct != productId) { return false; }
    for(auto const& setting : interfaces) {
        if(setting.number == controlInterface && setting.interfaceClass == vendorClass
           && setting.protocol == controlProtocol)
        {
            return true;
        }
    }
    return false;
}

/// The vendor requests of a session: bmRequestType 0x41 (host to device, vendor, interface: USB 2.0 Table 9-2),
/// wIndex the control interface, wValue 0, no data stage.
enum class Request : std::uint8_t {
    open  = 0x01,
    close = 0x02,
    alive = 0x03,
};

inline constexpr std::uint8_t requestType{0x41};

/// How often a host in a session says `Request::alive` at least, and how long the probe waits for it before the session
/// is over: room for a host that is busy for a few seconds, and a session of a host that is gone ends within seconds.
inline constexpr std::chrono::seconds aliveEvery{1};
inline constexpr std::chrono::seconds aliveLost{10};
static_assert(aliveLost >= 5 * aliveEvery);

/// The serial number string of a probe: its 32-bit serial as eight upper-case hexadecimal digits, the most significant
/// first - what the printer writes for it everywhere (`{:08X}`).
constexpr std::array<char,
                     8>
serialText(std::uint32_t serial) {
    constexpr std::string_view digits{"0123456789ABCDEF"};
    std::array<char, 8>        text{};
    for(std::size_t i = 0; i != text.size(); ++i) {
        text[text.size() - 1 - i] = digits[(serial >> (4U * i)) & 0xFU];
    }
    return text;
}

/// serialText() read back; in either case of the digits, as a person types it. nullopt: not eight hexadecimal digits.
constexpr std::optional<std::uint32_t> serialOf(std::string_view text) {
    if(text.size() != 8) { return std::nullopt; }
    std::uint32_t serial{};
    for(char const c : text) {
        std::uint32_t digit{};
        if(c >= '0' && c <= '9') {
            digit = static_cast<std::uint32_t>(c - '0');
        } else if(c >= 'A' && c <= 'F') {
            digit = static_cast<std::uint32_t>(c - 'A' + 10);
        } else if(c >= 'a' && c <= 'f') {
            digit = static_cast<std::uint32_t>(c - 'a' + 10);
        } else {
            return std::nullopt;
        }
        serial = (serial << 4U) | digit;
    }
    return serial;
}

static_assert(serialText(0x00C0'FFEEU)
              == std::array{'0',
                            '0',
                            'C',
                            '0',
                            'F',
                            'F',
                            'E',
                            'E'});
static_assert(serialOf("00c0FFee") == 0x00C0'FFEEU && !serialOf("00C0FFE").has_value()
              && !serialOf("00C0FFEG").has_value());

}   // namespace uc_log::probe::usb
