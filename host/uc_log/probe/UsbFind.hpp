#pragma once
// How the printer finds a Kvasir debug probe among the devices on USB (uc_log/probe/Usb.hpp): which device is one,
// which of them a printer takes, and what it says when it takes none. Everything of it but the USB library's calls -
// UsbLibusb.cpp reads the descriptors and strings and hands them here - so that the host tests reach it. Which device
// is a probe at all is Usb.hpp's isProbe(), which the probe's own tests hold its descriptors against.
#include "uc_log/probe/Usb.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace uc_log::probe::usb {

/// A probe as the search found it.
struct Candidate {
    std::optional<std::uint32_t>
                serial;   // its serial number string read back; nullopt: unread, or none of ours
    std::string product{};
    std::string where{};    // "bus 3 port 1.4"
    std::string unread{};   // why the strings could not be read (the library's text)
};

/// The serial a serial number string says (serialOf); nullopt where it is no probe's.
constexpr std::optional<std::uint32_t> serialOfString(std::optional<std::string_view> text) {
    return text ? serialOf(*text) : std::nullopt;
}

/// The probe by its serial as a person reads it, or why there is none to read.
inline std::string serialName(Candidate const& probe) {
    if(probe.serial) {
        auto const text = serialText(*probe.serial);
        return std::string{text.begin(), text.end()};
    }
    return "(serial unread: " + probe.unread + ")";
}

/// Which of `found` a printer takes: the one whose serial is `serial`, or with none asked for the only one there is.
/// Throws std::runtime_error saying what a person does about it: none there (and which there are, where one was
/// asked for), or several and none named.
inline std::size_t choose(std::span<Candidate const>   found,
                          std::optional<std::uint32_t> serial) {
    std::vector<std::size_t> chosen;
    for(std::size_t i = 0; i != found.size(); ++i) {
        if(!serial || found[i].serial == serial) { chosen.push_back(i); }
    }
    if(chosen.empty()) {
        if(!serial) { throw std::runtime_error{"no Kvasir probe on USB"}; }
        auto const  asked = serialText(*serial);
        std::string text = "no Kvasir probe " + std::string{asked.begin(), asked.end()} + " on USB";
        for(auto const& probe : found) { text += "; " + serialName(probe) + " at " + probe.where; }
        throw std::runtime_error{text};
    }
    if(chosen.size() > 1) {
        std::string text
          = std::to_string(chosen.size()) + " Kvasir probes on USB: name one with --usb_probe:";
        for(auto const i : chosen) {
            text += " " + serialName(found[i]) + " (" + found[i].where + ")";
        }
        throw std::runtime_error{text};
    }
    return chosen.front();
}

/// Four lower-case hexadecimal digits, as lsusb and udev write an id.
inline std::string idText(std::uint16_t id) {
    constexpr std::string_view digits{"0123456789abcdef"};
    std::string                text(4, '0');
    for(std::size_t i = 0; i != text.size(); ++i) {
        text[text.size() - 1 - i] = digits[(static_cast<unsigned>(id) >> (4U * i)) & 0xFU];
    }
    return text;
}

/// What a printer says when the chosen probe does not open: `accessDenied` where the system refused this user
/// (Linux: no udev rule gives it the device), else the library's `why`.
inline std::string openRefusal(Candidate const& probe,
                               bool             accessDenied,
                               std::string_view why) {
    if(accessDenied) {
        return "the Kvasir probe at " + probe.where + ": no permission to open it (a udev rule for "
             + idText(vendorId) + ":" + idText(productId) + ")";
    }
    return "the Kvasir probe at " + probe.where + ": " + std::string{why};
}

/// What is said when `probe` (its name) is held on USB: one program has it there, several reach it over the
/// network. Whether this one is on a network is not known here: only the probe could say it.
inline std::string heldText(std::string_view probe) {
    return std::string{probe}
         + ": another program has it open on USB (another printer?). If it is on the network too: "
           "--host ADDRESS";
}

}   // namespace uc_log::probe::usb
