#pragma once

// The printer's readers: the reader loop (RttReader.hpp) on each transport the printer has, made here so that only two
// translation units compile the loop's members - ReaderJLink.cpp for the J-Link, ReaderProbe.cpp for a Kvasir debug
// probe.

#include "uc_log/printer/ReaderPort.hpp"
#include "uc_log/printer/RttReader.hpp"

#include <memory>
#include <utility>

namespace uc_log::printer {

std::unique_ptr<ReaderPort> makeJLinkReader(ReaderConnection connection,
                                            ReaderSink       sink,
                                            ImageSource      image,
                                            ReaderOptions    options,
                                            DuplexBridge     duplexBridge);

/// `connection.host` is the probe's address; without one the probe is on USB (`connection.kvasirOnUsb`) or the one a
/// search finds, either named by `connection.probe`. Its scriptFile means nothing to it.
std::unique_ptr<ReaderPort> makeProbeReader(ReaderConnection connection,
                                            ReaderSink       sink,
                                            ImageSource      image,
                                            ReaderOptions    options,
                                            DuplexBridge     duplexBridge);

inline std::unique_ptr<ReaderPort> makeReader(Backend          backend,
                                              ReaderConnection connection,
                                              ReaderSink       sink,
                                              ImageSource      image,
                                              ReaderOptions    options,
                                              DuplexBridge     duplexBridge) {
    auto* const make = backend == Backend::probe ? makeProbeReader : makeJLinkReader;
    return make(std::move(connection),
                std::move(sink),
                std::move(image),
                std::move(options),
                std::move(duplexBridge));
}

}   // namespace uc_log::printer
