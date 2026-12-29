// The printer's reader on a Kvasir debug probe (uc_log/probe/ProbeTransport.hpp): its members instantiated once, and
// the one place that makes one (printer/Readers.hpp). The only translation unit of the printer that sees the probe's
// wire protocol.
#include "uc_log/printer/Readers.hpp"
#include "uc_log/printer/RttReaderImpl.hpp"
#include "uc_log/probe/ProbeTransport.hpp"

#include <exception>
#include <fmt/format.h>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

template struct BasicRttReader<uc_log::probe::ProbeTransport>;

namespace uc_log::printer {

std::unique_ptr<BackendReader> makeProbeReader(ReaderConnection connection,
                                               ReaderSink       sink,
                                               ImageSource      image,
                                               ReaderOptions    options,
                                               DuplexBridge     duplexBridge) {
    return std::make_unique<BasicRttReader<uc_log::probe::ProbeTransport>>(std::move(connection),
                                                                           std::move(sink),
                                                                           std::move(image),
                                                                           std::move(options),
                                                                           std::move(duplexBridge));
}

TargetPort::ProbeList listDebugProbes() {
    using uc_log::probe::ProbeTransport;
    TargetPort::ProbeList out;
    // one of the two failing (a printer without USB, no network) does not hide what the other finds
    auto const add = [&out](std::string_view where, auto const& list) {
        try {
            for(auto const& p : list()) {
                out.probes.push_back({.serialNumber = p.serialNumber,
                                      .product      = p.product,
                                      .nickName     = p.nickName,
                                      .onUsb        = p.onUsb,
                                      .kvasir       = true});
            }
        } catch(std::exception const& e) {
            out.notes.push_back(
              fmt::format("Kvasir probes {} could not be looked for: {}", where, e.what()));
        }
    };
    add("on USB", [] { return ProbeTransport::listUsb(); });
    add("on the network", [] { return ProbeTransport::listFound(); });
    return out;
}

std::string probeRefuses(std::string_view device) {
    if(uc_log::probe::targetOf(device)) { return {}; }
    return fmt::format("a Kvasir probe reaches an RP2350 only, not {}", device);
}

}   // namespace uc_log::printer
