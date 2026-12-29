// The printer's reader on the J-Link: its members instantiated once for every program of the printer, and the one
// place that makes one (printer/Readers.hpp). The host tests instantiate the reader on their own transports themselves.
#include "uc_log/printer/Readers.hpp"
#include "uc_log/printer/RttReaderImpl.hpp"

#include <memory>
#include <utility>

template struct BasicRttReader<JLink>;

namespace uc_log::printer {

std::unique_ptr<BackendReader> makeJLinkReader(ReaderConnection connection,
                                               ReaderSink       sink,
                                               ImageSource      image,
                                               ReaderOptions    options,
                                               DuplexBridge     duplexBridge) {
    return std::make_unique<BasicRttReader<JLink>>(std::move(connection),
                                                   std::move(sink),
                                                   std::move(image),
                                                   std::move(options),
                                                   std::move(duplexBridge));
}

TargetPort::ProbeList listJLinks() {
    if(!JLink::builtIn) {
        return {.probes = {},
                .notes
                = {"J-Links are not looked for: this printer is built without SEGGER's J-Link "
                   "library"}};
    }
    TargetPort::ProbeList out;
    for(auto const& p : JLink::listProbes()) {
        out.probes.push_back({.serialNumber = p.serialNumber,
                              .product      = p.product,
                              .nickName     = p.nickName,
                              .onUsb        = p.onUsb,
                              .kvasir       = false});
    }
    return out;
}

}   // namespace uc_log::printer
