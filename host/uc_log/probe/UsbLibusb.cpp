// UsbPort.hpp on libusb-1.0: a Kvasir debug probe's device found by its ids and the protocol byte of its interface 0,
// opened, both interfaces claimed, synchronous bulk transfers. Each port has its own libusb context, so a port is all
// one printer's reader has to do with libusb and two never share state. Which device is a probe and which one is
// taken is UsbFind.hpp's; here are only the library's calls that feed it.
//
// The context outlives everything made of it: a device list is freed, and a handle closed, before libusb_exit().
// libusb.h (libusb_device): libusb_open() adds a reference to the device "which is later destroyed by libusb_close()",
// so the list may go as soon as the chosen device is open.
//
// What libusb says is taken as its documentation (libusb.h, 1.0.30) states it - not checked against a datasheet, there
// is none: a timeout of 0 waits for ever (a port never asks for one); a transfer that times out counts what it moved;
// an IN transfer whose buffer is no whole number of packets can end in an overflow; LIBUSB_ERROR_PIPE is a STALL,
// LIBUSB_ERROR_NO_DEVICE a device that is gone, LIBUSB_ERROR_BUSY an interface another program has claimed,
// LIBUSB_ERROR_ACCESS a device this user may not open (Linux: a udev rule that gives the seat's user access).
#include "uc_log/probe/UsbFind.hpp"
#include "uc_log/probe/UsbPort.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fmt/format.h>
#include <libusb.h>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace uc_log::probe {
namespace {

    // An array libusb hands out as its first element and a count: the one place such a pair becomes a span.
    template<typename T,
             typename Count>
    std::span<T> cArray(T*    first,
                        Count count) {
#ifdef __clang__
    #pragma clang diagnostic push
    #pragma clang diagnostic ignored "-Wunsafe-buffer-usage-in-container"
#endif
        return count <= 0 || first == nullptr
               ? std::span<T>{}
               : std::span<T>{first, static_cast<std::size_t>(count)};
#ifdef __clang__
    #pragma clang diagnostic pop
#endif
    }

    UsbStatus statusOf(int result) {
        switch(result) {
        case LIBUSB_SUCCESS:         return UsbStatus::done;
        case LIBUSB_ERROR_TIMEOUT:   return UsbStatus::timedOut;
        case LIBUSB_ERROR_PIPE:      return UsbStatus::stalled;
        case LIBUSB_ERROR_NO_DEVICE: return UsbStatus::gone;
        case LIBUSB_ERROR_OVERFLOW:  return UsbStatus::overflow;
        default:                     return UsbStatus::failed;
        }
    }

    std::string errorText(int result) { return libusb_strerror(result); }

    unsigned int timeoutOf(std::chrono::milliseconds timeout) {
        return static_cast<unsigned int>(
          std::clamp<std::chrono::milliseconds::rep>(timeout.count(), 1, 60'000));
    }

    class Context {
    public:
        Context() {
            if(auto const result = libusb_init_context(&context_, nullptr, 0);
               result != LIBUSB_SUCCESS)
            {
                throw std::runtime_error{fmt::format("libusb: {}", errorText(result))};
            }
        }

        Context(Context const&)            = delete;
        Context& operator=(Context const&) = delete;

        ~Context() { libusb_exit(context_); }

        [[nodiscard]] libusb_context* get() const { return context_; }

    private:
        libusb_context* context_{};
    };

    // every device of the context, freed with the list
    class DeviceList {
    public:
        explicit DeviceList(Context const& context) {
            auto const count = libusb_get_device_list(context.get(), &list_);
            if(count < 0) {
                throw std::runtime_error{
                  fmt::format("libusb: the device list: {}", errorText(static_cast<int>(count)))};
            }
            count_ = count;
        }

        DeviceList(DeviceList const&)            = delete;
        DeviceList& operator=(DeviceList const&) = delete;

        ~DeviceList() { libusb_free_device_list(list_, 1); }

        [[nodiscard]] std::span<libusb_device* const> devices() const {
            return cArray(list_, count_);
        }

    private:
        libusb_device** list_{};
        ssize_t         count_{};
    };

    // the device and its first configuration's interface settings, as usb::isProbe() judges them
    bool isProbe(libusb_device* device) {
        libusb_device_descriptor descriptor{};
        if(libusb_get_device_descriptor(device, &descriptor) != LIBUSB_SUCCESS) { return false; }
        libusb_config_descriptor* config{};
        if(libusb_get_config_descriptor(device, 0, &config) != LIBUSB_SUCCESS) { return false; }
        std::vector<usb::InterfaceSeen> seen;
        for(auto const& interface : cArray(config->interface, config->bNumInterfaces)) {
            for(auto const& setting : cArray(interface.altsetting, interface.num_altsetting)) {
                seen.push_back(usb::InterfaceSeen{.number         = setting.bInterfaceNumber,
                                                  .interfaceClass = setting.bInterfaceClass,
                                                  .protocol       = setting.bInterfaceProtocol});
            }
        }
        libusb_free_config_descriptor(config);
        return usb::isProbe(descriptor.idVendor, descriptor.idProduct, seen);
    }

    std::string whereOf(libusb_device* device) {
        std::array<std::uint8_t, 8> ports{};
        auto const                  count
          = libusb_get_port_numbers(device, ports.data(), static_cast<int>(ports.size()));
        std::string path;
        for(int i = 0; i < count; ++i) {
            path += fmt::format("{}{}", i == 0 ? "" : ".", ports[static_cast<std::size_t>(i)]);
        }
        return fmt::format("bus {} port {}", libusb_get_bus_number(device), path);
    }

    class Handle {
    public:
        explicit Handle(libusb_device* device) {
            if(auto const result = libusb_open(device, &handle_); result != LIBUSB_SUCCESS) {
                handle_ = nullptr;
                result_ = result;
            }
        }

        Handle(Handle&& other) noexcept
          : handle_{std::exchange(other.handle_,
                                  nullptr)}
          , result_{other.result_} {}

        Handle(Handle const&)            = delete;
        Handle& operator=(Handle const&) = delete;
        Handle& operator=(Handle&&)      = delete;

        ~Handle() {
            if(handle_ != nullptr) { libusb_close(handle_); }
        }

        [[nodiscard]] libusb_device_handle* get() const { return handle_; }

        [[nodiscard]] int result() const { return result_; }

    private:
        libusb_device_handle* handle_{};
        int                   result_{LIBUSB_SUCCESS};
    };

    std::optional<std::string> stringOf(Handle const& handle,
                                        std::uint8_t  index) {
        if(index == 0) { return std::nullopt; }
        std::array<unsigned char, 128> text{};
        auto const length = libusb_get_string_descriptor_ascii(handle.get(),
                                                               index,
                                                               text.data(),
                                                               static_cast<int>(text.size()));
        if(length < 0) { return std::nullopt; }
        std::string out(static_cast<std::size_t>(length), '\0');
        std::memcpy(out.data(), text.data(), out.size());
        return out;
    }

    // The probes of a device list: their devices (the list's) and what the search knows of them.
    struct Found {
        std::vector<libusb_device*> devices;
        std::vector<usb::Candidate> candidates;
    };

    Found probesOn(DeviceList const& list) {
        Found found;
        for(auto* const device : list.devices()) {
            if(!isProbe(device)) { continue; }
            usb::Candidate probe{.serial  = std::nullopt,
                                 .product = {},
                                 .where   = whereOf(device),
                                 .unread  = {}};
            Handle const   handle{device};
            if(handle.get() == nullptr) {
                probe.unread = errorText(handle.result());
            } else {
                libusb_device_descriptor descriptor{};
                if(libusb_get_device_descriptor(device, &descriptor) == LIBUSB_SUCCESS) {
                    probe.serial  = usb::serialOfString(stringOf(handle, descriptor.iSerialNumber));
                    probe.product = stringOf(handle, descriptor.iProduct).value_or("");
                }
                if(!probe.serial) { probe.unread = "not a Kvasir probe's serial number"; }
            }
            found.devices.push_back(device);
            found.candidates.push_back(std::move(probe));
        }
        return found;
    }

    class LibusbPort final : public UsbPort {
    public:
        LibusbPort(std::unique_ptr<Context> context,
                   Handle&&                 handle,
                   std::string              what)
          : context_{std::move(context)}
          , handle_{std::move(handle)}
          , what_{std::move(what)} {
            for(auto const interface : {usb::controlInterface, usb::streamInterface}) {
                // a kernel driver bound to a vendor interface is none of ours (Linux binds none; a stale one is let go)
                static_cast<void>(libusb_set_auto_detach_kernel_driver(handle_.get(), 1));
                if(auto const result = libusb_claim_interface(handle_.get(), interface);
                   result != LIBUSB_SUCCESS)
                {
                    release(claimed_);
                    throw std::runtime_error{result == LIBUSB_ERROR_BUSY
                                               ? usb::heldText(what_)
                                               : fmt::format("{}: its interface {}: {}",
                                                             what_,
                                                             interface,
                                                             errorText(result))};
                }
                ++claimed_;
            }
        }

        LibusbPort(LibusbPort const&)            = delete;
        LibusbPort& operator=(LibusbPort const&) = delete;

        ~LibusbPort() override { release(claimed_); }

        UsbResult out(UsbPipe                    pipe,
                      std::span<std::byte const> bytes,
                      std::chrono::milliseconds  timeout) override {
            auto& buffer = outBuffer_[index(pipe)];
            buffer.resize(std::min(bytes.size(), std::size_t{INT_MAX}));
            std::memcpy(buffer.data(), bytes.data(), buffer.size());
            int        moved{};
            auto const result = libusb_bulk_transfer(handle_.get(),
                                                     endpointOf(pipe),
                                                     buffer.data(),
                                                     static_cast<int>(buffer.size()),
                                                     &moved,
                                                     timeoutOf(timeout));
            return UsbResult{.bytes  = static_cast<std::size_t>(std::max(moved, 0)),
                             .status = statusOf(result)};
        }

        UsbResult in(UsbPipe                   pipe,
                     std::span<std::byte>      into,
                     std::chrono::milliseconds timeout) override {
            auto& buffer = inBuffer_[index(pipe)];
            buffer.resize(
              std::min(into.size(), std::size_t{INT_MAX} / usb::packetSize * usb::packetSize));
            int        moved{};
            auto const result
              = libusb_bulk_transfer(handle_.get(),
                                     static_cast<unsigned char>(0x80U | endpointOf(pipe)),
                                     buffer.data(),
                                     static_cast<int>(buffer.size()),
                                     &moved,
                                     timeoutOf(timeout));
            auto const n = std::min(static_cast<std::size_t>(std::max(moved, 0)), into.size());
            std::memcpy(into.data(), buffer.data(), n);
            return UsbResult{.bytes = n, .status = statusOf(result)};
        }

        UsbStatus resetPipe(UsbPipe pipe) override {
            return statusOf(libusb_set_interface_alt_setting(
              handle_.get(),
              pipe == UsbPipe::control ? usb::controlInterface : usb::streamInterface,
              0));
        }

        UsbStatus request(usb::Request request) override {
            auto const result = libusb_control_transfer(handle_.get(),
                                                        usb::requestType,
                                                        static_cast<std::uint8_t>(request),
                                                        0,
                                                        usb::controlInterface,
                                                        nullptr,
                                                        0,
                                                        timeoutOf(requestTimeout));
            return result < 0 ? statusOf(result) : UsbStatus::done;
        }

        [[nodiscard]] std::string describe() const override { return what_; }

    private:
        static constexpr std::chrono::milliseconds requestTimeout{1000};

        static constexpr std::size_t index(UsbPipe pipe) {
            return pipe == UsbPipe::control ? 0 : 1;
        }

        static constexpr unsigned char endpointOf(UsbPipe pipe) {
            return pipe == UsbPipe::control ? usb::controlEndpoint : usb::streamEndpoint;
        }

        void release(int count) {
            std::array const interfaces{usb::controlInterface, usb::streamInterface};
            for(int i = 0; i != count; ++i) {
                static_cast<void>(
                  libusb_release_interface(handle_.get(), interfaces[static_cast<std::size_t>(i)]));
            }
        }

        std::unique_ptr<Context>                  context_;
        Handle                                    handle_;
        std::string                               what_;
        int                                       claimed_{};
        std::array<std::vector<unsigned char>, 2> outBuffer_{};
        std::array<std::vector<unsigned char>, 2> inBuffer_{};
    };

}   // namespace

std::vector<UsbProbeInfo> listUsbProbes() {
    Context const             context{};
    DeviceList const          list{context};
    std::vector<UsbProbeInfo> out;
    for(auto const& probe : probesOn(list).candidates) {
        out.push_back(UsbProbeInfo{.serial  = probe.serial.value_or(0),
                                   .product = probe.product,
                                   .where   = probe.where});
    }
    return out;
}

std::unique_ptr<UsbPort> openUsbPort(std::optional<std::uint32_t> serial) {
    auto                  context = std::make_unique<Context>();
    std::optional<Handle> handle;
    std::string           what;
    {
        DeviceList const list{*context};
        auto const       found = probesOn(list);
        auto const       index = usb::choose(found.candidates, serial);
        auto const&      probe = found.candidates[index];
        Handle           opened{found.devices[index]};
        if(opened.get() == nullptr) {
            throw std::runtime_error{usb::openRefusal(probe,
                                                      opened.result() == LIBUSB_ERROR_ACCESS,
                                                      errorText(opened.result()))};
        }
        what = fmt::format("Kvasir probe {} on USB ({})", usb::serialName(probe), probe.where);
        handle.emplace(std::move(opened));
    }   // the list freed here, while the context is there: the handle holds its own reference to the device
    // a port that throws (an interface another program has claimed) closes the handle and then ends the context
    return std::make_unique<LibusbPort>(std::move(context), std::move(*handle), std::move(what));
}

bool usbBuiltIn() { return true; }

}   // namespace uc_log::probe
