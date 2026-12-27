#pragma once
// Kvasir debug probes found on the network through slook (uc_log/probe/Discovery.hpp): one question to each place asked -
// slook's multicast group, or addresses a caller knows - and the answers that come within a bounded time on the
// printer's clock. A probe answers the port that asked. Each probe is listed once, however often it answers (a question
// to the group and to its address, two of its addresses); what is no answer is passed over.
//
// The datagrams go through a DatagramPort: a UDP socket (UdpDatagrams), or a test's fake that answers on the printer's
// virtual time.
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/LocalAddresses.hpp"
#include "uc_log/probe/Discovery.hpp"
#include "uc_log/probe/HostWire.hpp"

#include <algorithm>
#include <array>
#include <boost/asio/buffer.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/multicast.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/system/error_code.hpp>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <fmt/format.h>
#include <memory>
#include <optional>
#include <slook/slook.hpp>
#include <slook/slook_types.hpp>
#include <slook/std_lookup.hpp>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace uc_log::probe {

/// A datagram received: from which address, how many bytes.
struct Datagram {
    std::string from{};
    std::size_t size{};
};

/// Where a question goes, an address and a UDP port: slook's group unless named, which every probe on the link hears.
struct AskAt {
    std::string   address{slook::defaultGroup};
    std::uint16_t port{slook::defaultPort};
};

/// Datagrams to probes and from them.
class DatagramPort {
public:
    DatagramPort()                               = default;
    DatagramPort(DatagramPort const&)            = delete;
    DatagramPort& operator=(DatagramPort const&) = delete;
    virtual ~DatagramPort()                      = default;

    /// `bytes` to `at`. One the network does not take (no route, no such address) is dropped: nothing answers it.
    virtual void send(AskAt const&               at,
                      std::span<std::byte const> bytes) = 0;

    /// One datagram that came until `deadline` (the printer's clock), its bytes into `into`; nullopt: none came.
    virtual std::optional<Datagram> receive(std::span<std::byte>               into,
                                            uc_log::printer::Clock::time_point deadline) = 0;
};

/// An IPv4 UDP socket on any port of this machine. Its waits are real time.
class UdpDatagrams final : public DatagramPort {
public:
    UdpDatagrams() {
        boost::system::error_code ec;
        socket_.open(boost::asio::ip::udp::v4(), ec);
        if(!ec) { socket_.bind({boost::asio::ip::udp::v4(), 0}, ec); }
        open_ = !ec;
    }

    /// To a multicast group: once from every interface that takes multicast (multicastIpv4Sources) - a probe on a
    /// network other than the default route's answers too - and by the default route where none is found.
    void send(AskAt const&               at,
              std::span<std::byte const> bytes) override {
        if(!open_) { return; }
        boost::system::error_code ec;
        auto const                address = boost::asio::ip::make_address(at.address, ec);
        if(ec) { return; }
        auto const datagram = boost::asio::buffer(bytes.data(), bytes.size());
        boost::asio::ip::udp::endpoint const to{address, at.port};
        if(!address.is_multicast() || !address.is_v4()) {
            socket_.send_to(datagram, to, 0, ec);
            return;
        }
        bool sent = false;
        for(auto const& source : uc_log::printer::multicastIpv4Sources()) {
            auto const from = boost::asio::ip::make_address_v4(source, ec);
            if(ec) { continue; }
            socket_.set_option(boost::asio::ip::multicast::outbound_interface{from}, ec);
            if(ec) { continue; }
            socket_.send_to(datagram, to, 0, ec);
            sent = sent || !ec;
        }
        if(!sent) {
            socket_.set_option(boost::asio::ip::multicast::outbound_interface{}, ec);
            socket_.send_to(datagram, to, 0, ec);
        }
    }

    std::optional<Datagram> receive(std::span<std::byte>               into,
                                    uc_log::printer::Clock::time_point deadline) override {
        using Clock = uc_log::printer::Clock;
        if(!open_) {
            Clock::sleep_until(deadline);
            return std::nullopt;
        }
        std::optional<boost::system::error_code> result;
        std::size_t                              got{};
        boost::asio::ip::udp::endpoint           sender;
        socket_.async_receive_from(boost::asio::buffer(into.data(), into.size()),
                                   sender,
                                   [&](boost::system::error_code const& e, std::size_t n) {
                                       result = e;
                                       got    = n;
                                   });
        auto const now = Clock::now();
        io_.restart();
        if(deadline > now) {
            io_.run_for(
              std::chrono::duration_cast<std::chrono::steady_clock::duration>(deadline - now));
        }
        if(!result) {
            // not by the deadline: cancelled, its handler has run when this returns (a datagram of the same moment
            // is taken)
            boost::system::error_code ec;
            socket_.cancel(ec);
            io_.restart();
            io_.run();
        }
        if(!result || *result) { return std::nullopt; }
        return Datagram{.from = sender.address().to_string(), .size = got};
    }

private:
    boost::asio::io_context      io_{};
    boost::asio::ip::udp::socket socket_{io_};
    bool                         open_{};
};

/// A probe that answered.
struct FoundProbe {
    std::string   address{};   // where its answer came from: where it is reached
    std::string   name{};
    std::uint16_t controlPort{};
    /// What it says of itself; nullopt: in a form this program does not know (another version of ProbeInfo).
    std::optional<discovery::ProbeInfo> info{};

    /// Built from another text of Wire.hpp than this program: it does not talk to it before its firmware is updated.
    [[nodiscard]] bool otherSchema() const { return !info || info->schemaHash != schemaHash; }

    /// Its serial number as its messages show it; empty: not known.
    [[nodiscard]] std::string serialText() const {
        return info ? fmt::format("{:08X}", info->serial) : std::string{};
    }

    /// The same probe: by the serial number, by the address where one of them does not tell it.
    [[nodiscard]] bool sameAs(FoundProbe const& other) const {
        return info && other.info ? info->serial == other.info->serial
                                  : address == other.address && controlPort == other.controlPort;
    }
};

/// The question to every place in `askAt`, then the answers that come within `wait`, in the order they came, each probe
/// once. A caller that looks for one probe waits as long: no name is known to name one probe alone before every answer
/// is in - a probe's name is the host name stored in its settings, which two probes may share, and one probe's name may
/// be another's serial number.
inline std::vector<FoundProbe> findProbes(DatagramPort&             port,
                                          std::span<AskAt const>    askAt,
                                          std::chrono::milliseconds wait) {
    using Clock    = uc_log::printer::Clock;
    auto const end = Clock::now() + wait;

    std::vector<FoundProbe> found;
    std::string             from;   // the address of the datagram that is read
    auto const              hear = [&](slook::StdService const& service, slook::Endpoint const&) {
        FoundProbe const probe{.address     = from,
                               .name        = service.name.substr(discovery::servicePrefix.size()),
                               .controlPort = service.port,
                               .info        = slook::readInfo<discovery::ProbeInfo>(service.info)};
        if(std::ranges::none_of(found, [&](FoundProbe const& f) { return f.sameAs(probe); })) {
            found.push_back(probe);
        }
    };

    AskAt at;   // where the question goes: a name too, which slook's own Endpoint does not hold
    slook::StdLookup lookup{
      [&](std::optional<slook::Endpoint> const&, std::span<std::byte const> datagram) {
          port.send(at, datagram);
          return true;
      }};
    for(auto const& place : askAt) {
        at = place;
        lookup.findServices(discovery::everyProbe, hear);
    }

    // one byte more than slook's longest datagram: a longer one does not parse
    std::array<std::byte, slook::maxDatagramBytes + 1> buffer{};
    while(auto const datagram = port.receive(buffer, end)) {
        from = datagram->from;
        // this side has no service: nothing is answered, and the Endpoint is not looked at
        lookup.messageCallback(slook::Endpoint{},
                               std::span{buffer}.first(std::min(datagram->size, buffer.size())));
    }
    return found;
}

/// Whether `name` names `probe`: its name, its serial number in decimal (as a probe list shows serial numbers), or
/// as 8 hexadecimal digits (as the probe's messages show it), with "0x" or without, either case.
inline bool names(std::string_view  name,
                  FoundProbe const& probe) {
    if(name.empty()) { return false; }
    if(name == probe.name) { return true; }
    if(!probe.info) { return false; }
    if(name == fmt::format("{}", probe.info->serial)) { return true; }
    auto hex = name;
    if(hex.starts_with("0x") || hex.starts_with("0X")) { hex = hex.substr(2); }
    std::uint32_t     value{};
    auto const* const last  = std::to_address(hex.end());
    auto const [end, error] = std::from_chars(std::to_address(hex.begin()), last, value, 16);
    return hex.size() == 8 && error == std::errc{} && end == last && value == probe.info->serial;
}

/// The probe of `found` that `name` names - empty: the one in `found`. Else why there is none to take.
inline std::expected<FoundProbe,
                     std::string>
pick(std::vector<FoundProbe> const& found,
     std::string_view               name) {
    std::vector<FoundProbe const*> matching;
    for(auto const& f : found) {
        if(name.empty() || names(name, f)) { matching.push_back(&f); }
    }
    auto const list = [&] {
        std::string out;
        for(auto const& f : found) {
            out += fmt::format("{}{} ({} at {})",
                               out.empty() ? "" : ", ",
                               f.name,
                               f.info ? f.serialText() : "serial number unknown",
                               f.address);
        }
        return out;
    };
    if(matching.size() == 1) { return *matching.front(); }
    if(found.empty()) {
        return std::unexpected{
          std::string{"no Kvasir probe answered on the network: give its address (--host)"}};
    }
    if(matching.empty()) {
        return std::unexpected{
          fmt::format("no Kvasir probe {:?} answered; these did: {}", name, list())};
    }
    return std::unexpected{
      name.empty()
        ? fmt::format("{} Kvasir probes answered: name one (--probe) - {}", found.size(), list())
        : fmt::format("{:?} names {} Kvasir probes: {}", name, matching.size(), list())};
}

}   // namespace uc_log::probe
