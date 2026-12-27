// UsbPort.hpp where libusb-1.0 was not found when the build was configured: there is no USB, and asking for it says
// so. The printer reaches a probe over the network all the same.
#include "uc_log/probe/UsbPort.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <vector>

namespace uc_log::probe {

namespace {
    [[noreturn]] void absent() {
        throw std::runtime_error{
          "this printer is built without USB (libusb-1.0 was not found when it was configured): "
          "reach the probe by its address with --host"};
    }
}   // namespace

std::vector<UsbProbeInfo> listUsbProbes() { absent(); }

std::unique_ptr<UsbPort> openUsbPort(std::optional<std::uint32_t> /*serial*/) { absent(); }

bool usbBuiltIn() { return false; }

}   // namespace uc_log::probe
