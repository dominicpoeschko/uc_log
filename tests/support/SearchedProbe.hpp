#pragma once

// A probe that is looked for (uc_log/probe/Finder.hpp), without a network: what it answers a search's datagram, through
// slook as a probe does.
#include "uc_log/probe/Finder.hpp"

#include <cstddef>
#include <optional>
#include <slook/slook.hpp>
#include <slook/std_lookup.hpp>
#include <span>
#include <string>
#include <vector>

namespace uc_log_test_probe {

/// The service a probe announces.
inline slook::StdService serviceOf(uc_log::probe::FoundProbe const& probe) {
    slook::StdService service{};
    service.name     = std::string{uc_log::probe::discovery::servicePrefix} + probe.name;
    service.port     = probe.controlPort;
    service.protocol = slook::Protocol::tcp;
    if(probe.info) { service.info = slook::infoOf<slook::StdVector>(*probe.info); }
    return service;
}

/// What the peer that has `service` sends the asker of `question`; empty: nothing.
inline std::vector<std::byte> answerOf(slook::StdService const&   service,
                                       std::span<std::byte const> question) {
    std::vector<std::byte> answer;
    slook::StdLookup       peer{
      [&](std::optional<slook::Endpoint> const& to, std::span<std::byte const> datagram) {
          // the announcement goes to the group, which a search does not hear
          if(to) { answer.assign(datagram.begin(), datagram.end()); }
          return true;
      }};
    peer.addService(service);
    peer.messageCallback(slook::Endpoint{}, question);
    return answer;
}

}   // namespace uc_log_test_probe
