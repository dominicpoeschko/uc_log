// The probe protocol's wire shape does not depend on plain char's signedness: this file is built twice, with
// -fsigned-char (char as on x86-64, the printer) and -funsigned-char (char as on ARM, the probe's firmware). Both
// builds hold Wire.hpp's pinned wireShape, for the std family and for the SDK's static one - every String<N> of the
// messages is a range of char.
#include "uc_log/probe/HostWire.hpp"
#include "uc_log/probe/Wire.hpp"

#include <aglio/serializer.hpp>
#include <cstddef>
#include <cstdint>
#include <kvasir/Util/ContainerFamily.hpp>

static_assert(uc_log::probe::HostWire::shape == uc_log::probe::wireShape,
              "the printer's messages have the pinned shape");
static_assert(uc_log::probe::Wire<Kvasir::StaticContainers>::shape == uc_log::probe::wireShape,
              "the probe's messages have the pinned shape");

// The flash messages' frames as the probe's static containers bound them: a request or an answer with its tag and its
// variant index, the frame's 4 bytes of length in front (Wire.hpp, the flash requests). A field changed moves these.
namespace {
using Static = uc_log::probe::Wire<Kvasir::StaticContainers>;

template<typename Message>
constexpr std::size_t requestFrame = 4 + 4 + 1 + aglio::maxSerializedSizeV<Message, std::uint32_t>;

template<typename Message>
constexpr std::size_t answerFrame
  = 4 + 4 + 1 + 1 + aglio::maxSerializedSizeV<Message, std::uint32_t>;
}   // namespace

static_assert(Static::fits,
              "every message of the probe's containers fits a frame");
static_assert(requestFrame<Static::FlashData> == 4117,
              "a FlashData: address, CRC, a sector");
static_assert(requestFrame<Static::FlashPlan> == 83,
              "a FlashPlan: a unit's address, its present sectors, their CRCs");
static_assert(requestFrame<Static::FlashVerify> == 51,
              "a FlashVerify: a unit, its present sectors, a SHA-256");
static_assert(requestFrame<Static::FlashBegin> == 14 && requestFrame<Static::FlashEnd> == 10
                && requestFrame<Static::FlashSync> == 9,
              "FlashBegin, FlashEnd, FlashSync");
static_assert(answerFrame<Static::FlashBegun> == 46 && answerFrame<Static::FlashPlanned> == 18
                && answerFrame<Static::FlashStored> == 10 && answerFrame<Static::FlashSynced> == 11
                && answerFrame<Static::FlashVerified> == 10,
              "the flash answers but FlashEnded");
static_assert(answerFrame<Static::FlashEnded> == 160,
              "a FlashEnded with its fault");

int main() { return 0; }
