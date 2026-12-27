// The printer's reader on a Kvasir debug probe (uc_log/probe/ProbeTransport.hpp): its members instantiated once, and
// the one place that makes one (printer/Readers.hpp). The only translation unit of the printer that sees the probe's
// wire protocol.
#include "uc_log/printer/Readers.hpp"
#include "uc_log/printer/RttReaderImpl.hpp"
#include "uc_log/probe/ProbeTransport.hpp"

#include <memory>
#include <utility>

template struct BasicRttReader<uc_log::probe::ProbeTransport>;

namespace uc_log::printer {

std::unique_ptr<ReaderPort> makeProbeReader(ReaderConnection connection,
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

}   // namespace uc_log::printer
