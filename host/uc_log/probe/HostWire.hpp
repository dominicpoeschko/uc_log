#pragma once
// A debug probe's messages (uc_log/probe/Wire.hpp) with a PC's containers. They have no capacity: what a client sends
// has to keep to uc_log::probe::Limit by itself (a probe's static containers refuse anything longer, and with it the
// connection).
#include "uc_log/probe/Wire.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace uc_log::probe {

struct StdContainers {
    template<typename T, std::size_t>
    using Vector = std::vector<T>;
    template<std::size_t>
    using String = std::string;
};

using HostWire = Wire<StdContainers>;

}   // namespace uc_log::probe
