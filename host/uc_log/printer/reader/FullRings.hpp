#pragma once

// The up rings that are full as an RTT source is opened: nobody read them for a while. An image that writes a record in
// pieces with no look at the record as a whole (LossPolicy::Silent) has cut its last records there, and the decoder is
// told where (RttChannel::cutsAtFullRing). Included only by RttReaderImpl.hpp.

#include "uc_log/printer/RttBlockInfo.hpp"
#include "uc_log/printer/RttChannel.hpp"
#include "uc_log/printer/RttControlBlock.hpp"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <vector>

namespace uc_log::printer::reader {

/// By up ring: the size of a full one, 0 for one with room. Empty: the block was not read, or is none.
template<typename TransportT>
std::vector<std::uint32_t> fullRings(TransportT&         jlink,
                                     RttBlockInfo const& block) {
    std::vector<std::byte> raw(rtt_block::bytesFor(block.totalBuffers));
    try {
        jlink.readMemory(block.address, raw);
    } catch(std::exception const&) { return {}; }
    rtt_block::View const view{raw};
    if(!view.hasId() || view.numUp() > view.descriptorsRead()) { return {}; }
    std::vector<std::uint32_t> full(view.numUp());
    for(std::size_t i = 0; i != full.size(); ++i) {
        auto const d = view.descriptor(i);
        if(d.offsetsInRange()
           && rtt_block::space(d.size, d.writeOffset, d.readOffset) < RttChannel::pieceBytes)
        {
            full[i] = d.size;
        }
    }
    return full;
}

}   // namespace uc_log::printer::reader
