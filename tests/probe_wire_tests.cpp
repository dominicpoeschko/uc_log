// uc_log/probe/Wire.hpp: the preamble, the frames and every message there and back, as a client has them; the bytes of
// a preamble, a request, a block and a search's messages as spelled out by hand.
#include "support/Check.hpp"
#include "uc_log/probe/DebugKeyText.hpp"
#include "uc_log/probe/Discovery.hpp"
#include "uc_log/probe/HostWire.hpp"

#include <aglio/packager.hpp>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <mp-units/systems/si.h>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using namespace uc_log::probe;

std::vector<std::byte> bytes(std::initializer_list<unsigned> values) {
    std::vector<std::byte> out;
    for(auto const v : values) { out.push_back(static_cast<std::byte>(v)); }
    return out;
}

using W = HostWire;

// the hash is a constant of the header's text: one value in every translation unit, and not the FNV offset it starts
// from (an empty or unread file)
static_assert(schemaHash != 0xCBF2'9CE4'8422'2325ULL);
static_assert(Preamble::check(Preamble::bytes(schemaHash),
                              schemaHash)
              == Preamble::Check::same);
static_assert(Preamble::check(Preamble::bytes(schemaHash + 1),
                              schemaHash)
              == Preamble::Check::otherSchema);
// std::vector has no worst case: only a probe's static containers can promise to fit a frame
static_assert(!W::fits);

// Whether the hashed text holds `what` (looked for at run time: a constant evaluation over the whole file runs out of
// steps).
bool inWireText(std::string_view what) {
    std::span<unsigned char const> const text{Detail::wireSource};
    for(std::size_t at = 0; at + what.size() <= text.size(); ++at) {
        std::size_t n{};
        while(n != what.size() && text[at + n] == static_cast<unsigned char>(what[n])) { ++n; }
        if(n == what.size()) { return true; }
    }
    return false;
}

// what the hashed text holds: the messages, not the preamble's or the frame's own code, nor the protocols beside it
// (whose bytes must not change with it)
void hashedText() {
    CHECK(inWireText("struct Wire") && inWireText("using Frame") && inWireText("using Preamble"),
          "the messages, the frame's and the preamble's names");
    CHECK(!inWireText("KvUpdate") && !inWireText("KvProbe?") && !inWireText("KvProbe!"),
          "not the update's opening nor the search's magics");
    CHECK(!inWireText("struct Preamble") && !inWireText("struct Framing")
            && !inWireText("struct Rpc"),
          "not the preamble's, the framing's or the requests' own code");
}

template<typename T>
std::vector<std::byte> framed(T const& message) {
    std::vector<std::byte> out;
    CHECK(Frame::append(out, message), "the message fits a frame");
    return out;
}

template<typename T>
void thereAndBack(T const&    message,
                  char const* what) {
    auto const bytes = framed(message);
    T          back{};
    auto const taken = Frame::take(bytes, back);
    CHECKF(taken.has_value() && *taken == bytes.size(), "%s: one whole frame", what);
    CHECKF(back == message, "%s: the same message", what);
    // every shorter piece of it is "not yet"
    for(std::size_t n = 0; n < bytes.size(); ++n) {
        T          part{};
        auto const r = Frame::take(std::span{bytes}.first(n), part);
        if(r.has_value() || r.error().kind != aglio::TakeErrorKind::needMore) {
            CHECKF(false, "%s: %zu of %zu bytes is not a frame yet", what, n, bytes.size());
            break;
        }
    }
}

void preamble() {
    auto const mine = Preamble::bytes(0x0123'4567'89AB'CDEFULL);
    CHECK(mine[0] == std::byte{'K'} && mine[7] == std::byte{'\n'}, "the magic first");
    CHECK(mine[8] == std::byte{0xEF} && mine[15] == std::byte{0x01}, "the hash, low byte first");
    CHECK(std::ranges::equal(mine,
                             bytes({'K',
                                    'v',
                                    'P',
                                    'r',
                                    'o',
                                    'b',
                                    'e',
                                    '\n',
                                    0xEF,
                                    0xCD,
                                    0xAB,
                                    0x89,
                                    0x67,
                                    0x45,
                                    0x23,
                                    0x01})),
          "all 16 bytes");
    auto other = mine;
    other[3]   = std::byte{'x'};
    CHECK(Preamble::check(other, 0x0123'4567'89AB'CDEFULL) == Preamble::Check::foreign,
          "another magic: not a probe");
    other    = mine;
    other[9] = std::byte{0};
    CHECK(Preamble::check(other, 0x0123'4567'89AB'CDEFULL) == Preamble::Check::otherSchema,
          "another hash: another schema");
}

// every field of the settings at an edge: the longest name, the last enumerator, octets of 0 and 255
W::ProbeSettings settingsAtTheirLimits() {
    namespace si = mp_units::si;
    W::ProbeSettings settings{.hostname     = {},
                              .mode         = AddressMode::fixed,
                              .address      = Ipv4{{255, 0, 2, 1}},
                              .prefix       = 30,
                              .gateway      = Ipv4{{0, 255, 0, 255}},
                              .swdClockMost = 0xFFFF'FFFFU * si::kilo<si::hertz>,
                              .leaveStuck   = true};
    settings.hostname.assign(Limit::name, 'n');
    return settings;
}

void requests() {
    namespace si = mp_units::si;
    std::uint32_t tag{1};
    auto const    request = [&](W::Body body, char const* what) {
        thereAndBack(W::Request{.tag = tag++, .body = std::move(body)}, what);
    };
    request(W::Hello{.client = "uc_log_printer"}, "Hello");
    request(W::Attach{.chip = Chip::rp2350, .core = 1, .speedCap = 25'000 * si::kilo<si::hertz>},
            "Attach");
    request(
      W::Attach{
        .chip     = Chip::rp2350,
        .core     = 0,
        .speedCap = 25'000 * si::kilo<si::hertz>,
        .debugKey = DebugKey{0x0F0E, 0x0D0C, 0x0B0A, 0x0908, 0x0706, 0x0504, 0x0302, 0x0100}
    },
      "Attach with a debug key");
    request(W::Attach{.chip       = Chip::rp2350,
                      .core       = 0,
                      .speedCap   = 25'000 * si::kilo<si::hertz>,
                      .debugKey   = std::nullopt,
                      .leaveStuck = true},
            "Attach that wants a stuck target left alone");
    request(W::Detach{}, "Detach");
    {
        W::Access access{};
        access.ops.push_back(
          AccessOp{.kind = AccessKind::read, .address = 0x2000'0000, .size = 64});
        access.ops.push_back(
          AccessOp{.kind = AccessKind::write, .address = 0x2000'0100, .size = 3});
        access.ops.push_back(
          AccessOp{.kind = AccessKind::writeWord, .address = 0x4000'0000, .value = 0xDEAD'BEEF});
        access.data = {std::byte{1}, std::byte{2}, std::byte{3}};
        request(access, "Access");
        W::Access full{};
        full.ops.assign(Limit::accessOps, AccessOp{.kind = AccessKind::read, .size = 1});
        full.data.assign(Limit::accessBytes, std::byte{0xA5});
        request(full, "Access at its limits");
    }
    request(W::Halt{}, "Halt");
    request(W::Go{}, "Go");
    request(W::CoreStatus{}, "CoreStatus");
    request(W::ReadRegisters{.which = 0x0007'FFFF}, "ReadRegisters");
    request(W::WriteRegister{.index = 15, .value = 0x1000'0201}, "WriteRegister");
    request(W::ClearBreakpoints{}, "ClearBreakpoints");
    {
        W::Reset reset{.kind         = ResetKind::line,
                       .haltAtVector = true,
                       .low          = Millis{20},
                       .before       = {}};
        reset.before.push_back(WriteWord{.address = 0x400D'8000, .value = 0x8000'0000});
        request(reset, "Reset");
    }
    {
        W::Transfer transfer{};
        transfer.ops.push_back(RawOp{.accessPort = false, .read = true, .address = 0, .data = 0});
        transfer.ops.push_back(
          RawOp{.accessPort = true, .read = false, .address = 0xC, .data = 0x1234'5678});
        request(transfer, "Transfer");
    }
    {
        W::Sequence sequence{
          .bits  = 51,
          .words = {0xFFFF'FFFFU, 0x0007'FFFFU}
        };
        request(sequence, "Sequence");
    }
    request(
      W::Reset{.kind = ResetKind::rescue, .haltAtVector = false, .low = Millis{0}, .before = {}},
      "Reset, the last kind there is");
    request(W::Status{}, "Status");
    request(W::Health{}, "Health");
    request(W::RttOpen{.block    = 0x2000'0100,
                       .buffers  = 3,
                       .epoch    = 0x2000'0000,
                       .lossless = true,
                       .resume   = {}},
            "RttOpen");
    request(
      W::RttOpen{
        .block    = 0x2000'0100,
        .buffers  = 3,
        .epoch    = 0,
        .lossless = true,
        .resume   = RttResume{.token = 0xFACE'0000'0000'0007ULL, .last = 0xFFFF'FFFF'FFFFULL}
    },
      "RttOpen that names its place and the last block it has");
    request(
      W::RttOpen{
        .block    = 0x2000'0100,
        .buffers  = 3,
        .epoch    = 0,
        .lossless = true,
        .resume   = RttResume{.token = 1, .last = std::nullopt}
    },
      "RttOpen that names its place and no block");
    {
        W::RttWrite write{.ring = 1, .data = {}};
        write.data.assign(Limit::rttData, std::byte{0x33});
        request(write, "RttWrite at its limit");
    }
    request(W::RttDrain{}, "RttDrain");
    request(W::RttClose{}, "RttClose");
    request(W::Wait{.address = 0x2000'0100,
                    .size    = 8,
                    .mask    = 0xFFFF'FFFF'FFFF'FFFFULL,
                    .what    = WaitFor::above,
                    .value   = 0x0102'0304'0506'0708ULL,
                    .timeout = Millis{600'000}},
            "Wait");
    request(W::ProfileStart{.cores = 3, .mode = ProfileMode::samples, .duration = Millis{5000}},
            "ProfileStart");
    request(W::ProfileStop{}, "ProfileStop");
    request(W::FlashBegin{}, "FlashBegin, no size stated");
    request(W::FlashBegin{.size = 0xFFFF'FFFFU}, "FlashBegin with a stated size");
    {
        W::FlashPlan plan{.address = 0xFFFF'0000, .present = 0xFFFF, .crcs = {}};
        plan.crcs.assign(Limit::unitSectors, 0xFFFF'FFFFU);
        request(plan, "FlashPlan at its limit");
        request(W::FlashPlan{.address = 0x1000'0000, .present = 0, .crcs = {}}, "FlashPlan, empty");
    }
    {
        W::FlashData data{.address = 0xFFFF'F000, .crc = 0xFFFF'FFFFU, .data = {}};
        data.data.assign(Limit::flashData, std::byte{0xC3});
        request(data, "FlashData at its limit");
        request(W::FlashData{.address = 0x1000'0000, .crc = 0, .data = {}}, "FlashData, empty");
    }
    request(W::FlashSync{}, "FlashSync");
    {
        W::FlashVerify verify{.address = 0xFFFF'0000, .present = 0xFFFE, .sha256 = {}};
        verify.sha256.fill(0xA5);
        verify.sha256.back() = 0x5A;
        request(verify, "FlashVerify");
    }
    request(W::FlashEnd{.halt = true}, "FlashEnd, halted at the vector");
    request(W::FlashEnd{.halt = false}, "FlashEnd, let run");
    request(W::Settings{}, "Settings");
    request(W::SettingsWrite{.settings = settingsAtTheirLimits()}, "SettingsWrite at its limits");
    request(W::SettingsWrite{}, "SettingsWrite, everything 0");
    request(W::Reboot{}, "Reboot");
}

void answers() {
    namespace si = mp_units::si;
    std::uint32_t tag{100};
    auto const    answer = [&](W::Reply reply, char const* what) {
        thereAndBack(W::Answer{.tag = tag++, .result = std::move(reply)}, what);
    };
    answer(W::Done{}, "Done");
    answer(
      W::Welcome{.session = 3, .serial = 0x1234'5678, .run = 0xFFFF'FFFFU, .build = "2026 a build"},
      "Welcome");
    {
        W::Welcome behindAPanic{
          .session = 3,
          .serial  = 0x1234'5678,
          .run     = 1,
          .build   = "2026 a build",
          .uptime  = ProbeTime{0xFFFF'FFFF'FFFFULL},
          .freed   = Freeing{},
          .start   = {.by       = StartedBy::debugger,
                               .before   = RunEnded::starved,
                               .failures = 0xFFFF'FFFFU,
                               .core     = 1,
                               .pc       = 0x1001'2344,
                               .code     = 0xFFFF'FFFEU,
                               .part     = {},
                               .lasted   = ProbeTime{0xFFFF'FFFF'FFFFULL}}
        };
        behindAPanic.build.assign(Limit::build, 'b');
        behindAPanic.start.part.assign(Limit::name, 'p');
        answer(behindAPanic, "Welcome at its limits: the run before failed");
    }
    {
        W::ProbeHealth health{.at             = ProbeTime{0xFFFF'FFFF'FFFFULL},
                              .turns          = 0xFFFF'FFFFU,
                              .netTurns       = 2,
                              .looks          = 3,
                              .heldBack       = 4,
                              .untold         = 5,
                              .burstsTimedOut = 6,
                              .samplesLost    = 7,
                              .dmaStuck       = 8,
                              .stacks         = {}};
        health.stacks.assign(Limit::cores, W::StackUse{.used = 0xFFFF'FFFEU, .size = 0xFFFF'FFFFU});
        answer(health, "ProbeHealth at its limits");
    }
    answer(W::Attached{.dpidr = 0x4C01'3477,
                       .cpuid = 0x411F'D210,
                       .speed = 37'500 * si::kilo<si::hertz>},
           "Attached");
    {
        W::Accessed accessed{};
        accessed.data.assign(Limit::accessBytes, std::byte{0x5A});
        answer(accessed, "Accessed at its limit");
    }
    answer(CoreState{.halted = true, .sleeping = false, .lockedUp = true}, "CoreState");
    answer(
      W::RegisterValues{
        .values = {1, 2, 3, 0xFFFF'FFFF}
    },
      "RegisterValues");
    {
        W::Transferred transferred{};
        transferred.answers.push_back(RawAnswer{.ack = 1, .parityOk = true, .data = 0x4C01'3477});
        transferred.answers.push_back(RawAnswer{.ack = 2, .parityOk = false, .data = 0});
        answer(transferred, "Transferred");
    }
    answer(
      W::ProbeStatus{
        .serial   = 7,
        .build    = "b",
        .uptime   = ProbeTime{123'456'789'012ULL},
        .sessions = 2,
        .attached = true,
        .dpidr    = 0x4C01'3477,
        .speed    = 50'000 * si::kilo<si::hertz>,
        .counters = Counters{.requests     = 1,
                              .waits        = 2,
                              .accessFaults = 3,
                              .parityErrors = 4,
                              .noAnswers    = 5,
                              .attaches     = 6,
                              .slowerSteps  = 7}
    },
      "ProbeStatus");
    {
        W::RttOpened opened{.session      = 0xFFFF'FFFFU,
                            .epoch        = 6,
                            .fenced       = true,
                            .staleSkipped = 133U,
                            .up           = {},
                            .down         = {},
                            .told         = {},
                            .token        = 0xFFFF'FFFF'FFFF'FFFFULL,
                            .resumed      = true,
                            .start        = PlaceStart::record};
        opened.up.assign(Limit::rttRings,
                         RttRing{.size = 4096, .namePointer = 0x1000'2000, .flags = 2});
        opened.down.push_back(RttRing{.size = 64, .namePointer = 0, .flags = 0});
        opened.told.assign(Limit::rttRings, 0xFFFF'FFFFU);
        answer(opened, "RttOpened at its limits");
        answer(W::RttOpened{}, "RttOpened, nothing skipped");
    }
    answer(W::RttWritten{.taken = 1024}, "RttWritten");
    answer(W::RttDrained{.mark = 77, .complete = true}, "RttDrained");
    answer(W::RttClosed{.mark = 78}, "RttClosed");
    answer(W::Waited{.met    = true,
                     .first  = 1,
                     .last   = 0xFFFF'FFFF'FFFF'FFFFULL,
                     .waited = ProbeTime{123'456},
                     .looks  = 7},
           "Waited");
    answer(W::ProfileStarted{.run = 3}, "ProfileStarted");
    answer(W::ProfileStopped{.run = 3}, "ProfileStopped");
    answer(
      W::FlashBegun{
        .base     = 0x1000'0000,
        .sector   = 4096,
        .block    = 0x1'0000,
        .size     = 0xFFFF'FFFFU,
        .sizeFrom = FlashSizeFrom::unknown,
        .jedec    = {0xEF, 0x40, 0x16},
        .slots    = 0xFF,
        .patience = Millis{0xFFFF'FFFFU},
        .rung     = FlashRung::pll,
        .clkSys   = 0xFFFF'FFFFU * si::hertz,
        .readMode = FlashReadMode::quadEBh,
        .divisor  = 0xFF
    },
      "FlashBegun at its limits");
    answer(W::FlashBegun{}, "FlashBegun, everything 0");
    answer(
      W::FlashPlanned{
        .wanted = 0xFFFF,
        .erase  = {FlashErase::block, FlashErase::block}
    },
      "FlashPlanned, one block");
    answer(
      W::FlashPlanned{
        .wanted = 0x0101,
        .erase  = {FlashErase::sectors, FlashErase::half}
    },
      "FlashPlanned, sectors and a half");
    answer(W::FlashStored{}, "FlashStored");
    answer(W::FlashSynced{.pending = 0xFF}, "FlashSynced");
    answer(W::FlashVerified{}, "FlashVerified");
    {
        FlashFault fault{
          .address  = 0xFFFF'F000,
          .stage    = FlashStage::busy,
          .expected = {},
          .found    = {},
          .status   = {0xFF, 0x80, 0x60},
          .pc       = 0x2000'0101U
        };
        fault.expected.fill(0x11);
        fault.found.fill(0xEE);
        answer(
          W::FlashEnded{
            .pending       = false,
            .sectors       = 0xFFFF'FFFFU,
            .equal         = 0xFFFF'FFFEU,
            .programmed    = 0xFFFF'FFFDU,
            .erasedSectors = 0xFFFF'FFFCU,
            .erasedHalves  = 0xFFFF'FFFBU,
            .erasedBlocks  = 0xFFFF'FFFAU,
            .retries       = 0xFFFF'FFF9U,
            .rung          = FlashRung::rosc,
            .readFellBack  = true,
            .control       = true,
            .times         = FlashTimes{.open     = Micros{0xFFFF'FFFFU},
                                        .plan     = Micros{1},
                                        .erase    = Micros{2},
                                        .program  = Micros{3},
                                        .verify   = Micros{4},
                                        .staging  = Micros{5},
                                        .chipIdle = Micros{6}},
            .fault         = fault
        },
          "FlashEnded with a fault, at its limits");
        answer(W::FlashEnded{.pending = true}, "FlashEnded, a call still in flight");
    }
    {
        auto running     = settingsAtTheirLimits();
        running.mode     = AddressMode::dhcp;
        running.hostname = "probe";
        answer(W::SettingsState{.stored = settingsAtTheirLimits(), .running = running},
               "SettingsState: stored and running differ");
    }
    thereAndBack(W::Answer{.tag    = 10,
                           .result = std::unexpected{Refusal{
                             .why = Failure::badSetting,
                             .at  = static_cast<std::uint8_t>(SettingField::swdClockMost)}}},
                 "a refusal of a setting, naming the field");
    thereAndBack(W::Answer{.tag = 11, .result = std::unexpected{Refusal{.why = Failure::store}}},
                 "a store that failed");
    thereAndBack(
      W::Answer{.tag = 9, .result = std::unexpected{Refusal{.why = Failure::accessFault, .at = 2}}},
      "a refusal");
    thereAndBack(W::Answer{.tag = 10, .result = std::unexpected{Refusal{.why = Failure::flash}}},
                 "a unit the flash does not hold");
    thereAndBack(W::Answer{.tag = 12, .result = std::unexpected{Refusal{.why = Failure::locked}}},
                 "a chip locked by a debug key");
    thereAndBack(W::Answer{.tag = 13, .result = std::unexpected{Refusal{.why = Failure::corrupt}}},
                 "a sector whose bytes in the target's RAM are not what its CRC says: the last "
                 "failure there is");
    CHECK(framed(W::Answer{.tag = 1, .result = std::unexpected{Refusal{.why = Failure::corrupt}}})
            == bytes({7, 0, 0, 0, 1, 0, 0, 0, 0, 20, 0}),
          "corrupt is failure 20, behind locked");
    thereAndBack(W::Answer{.tag = 14, .result = std::unexpected{Refusal{.why = Failure::noReset}}},
                 "a reset the target did not show");
    thereAndBack(
      W::Answer{.tag = 15, .result = std::unexpected{Refusal{.why = Failure::flashBusy}}},
      "a flash part that is still busy");
    CHECK(
      framed(W::Block{
        .at       = ProbeTime{0},
        .position = std::nullopt,
        .body = W::SessionEvent{.session = 1, .what = SessionChange::flashFailed, .client = {}}
    })
        == bytes({17, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 0, 8, 0, 0, 0, 0}),
      "flashFailed is session change 8, behind flashEnd");
}

// ---- the debug key's text (DebugKeyText.hpp): one 128-bit number, KEYn_0 its lowest 16 bits
constexpr DebugKey keyRows{0x0F0E, 0x0D0C, 0x0B0A, 0x0908, 0x0706, 0x0504, 0x0302, 0x0100};
static_assert(parseDebugKey("0100030205040706090B0A0D0C0F0E") == std::nullopt,
              "30 digits: too few");
static_assert(parseDebugKey("0100030205040706 0908 0B0A 0D0C 0F0E") == keyRows);
static_assert(parseDebugKey("  0x01000302050407060908\n0b0a0d0c0f0e\n") == keyRows,
              "0x, white space, either case");
static_assert(parseDebugKey("0X0100030205040706090B0A0D0C0F0E0") == std::nullopt,
              "33 digits: too many");
static_assert(parseDebugKey("0100030205040706 0908 0B0A 0D0C 0F0G") == std::nullopt,
              "a letter that is no digit");
static_assert(parseDebugKey("") == std::nullopt && parseDebugKey("0x") == std::nullopt);
static_assert(parseDebugKey("00000000000000000000000000000001")
                == DebugKey{1,
                            0,
                            0,
                            0,
                            0,
                            0,
                            0,
                            0},
              "the last digit is bits 3:0 of KEYn_0");
static_assert(parseDebugKey("80000000000000000000000000000000")
                == DebugKey{0,
                            0,
                            0,
                            0,
                            0,
                            0,
                            0,
                            0x8000},
              "the first is bits 127:124, KEYn_7's top");

// ---- the search (Discovery.hpp): a question, an answer, and what is neither
namespace D = discovery;
// an answer's fixed part counted by hand: the magic (8), the nonce (4), the schema hash (8), the serial number (4), the
// two ports (2 each), the sessions (1); then the name and the build stamp, each a length byte and that many bytes
constexpr std::size_t answerFixedBytes{8 + 4 + 8 + 4 + 2 + 2 + 1};
static_assert(D::questionBytes == 12
              && D::answerMostBytes == answerFixedBytes + (1 + 32) + (1 + 128));
static_assert(D::nameBytes == Limit::name && D::buildBytes == Limit::build,
              "an answer carries what the Welcome does");
static_assert(D::parseQuestion(D::question(0xA1B2'C3D4)) == 0xA1B2'C3D4U);
static_assert(D::question(0x0403'0201)[8] == std::byte{1}
                && D::question(0x0403'0201)[11] == std::byte{4},
              "the nonce, low byte first");
static_assert(D::Name::of("0123456789abcdef0123456789abcdefXYZ").view()
                == "0123456789abcdef0123456789abcdef",
              "a name longer than 32 bytes: cut");
static_assert(D::Build::of(std::string_view{
                             "app_firmware(0.1.0+0123456789abcdef0123456789abcdef01234567.dirty "
                             "2000-01-01 00:00:00 sanitize/size Clang-23.1.5)"})
                  .view()
                  .size()
                == 113,
              "a build stamp with a whole git hash: whole");

void searchMessages() {
    D::Answer const                           answer{.nonce       = 0xA1B2'C3D4,
                                                     .schemaHash  = schemaHash,
                                                     .serial      = 0x5100'0001,
                                                     .controlPort = 15373,
                                                     .streamPort  = 15374,
                                                     .sessions    = 3,
                                                     .name        = D::Name::of("probe-51000001"),
                                                     .build       = D::Build::of("v1.2-3-gabcdef")};
    std::array<std::byte, D::answerMostBytes> out{};
    auto const                                size = D::write(answer, out);
    CHECK(size == answerFixedBytes + 2 + 14 + 14, "the fixed part, two lengths, the two texts");
    auto const bytes = std::span<std::byte const>{out}.first(size);
    CHECK(D::parseAnswer(bytes) == answer, "there and back");
    CHECK(out[0] == std::byte{'K'} && out[7] == std::byte{'!'} && out[8] == std::byte{0xD4}
            && out[20] == std::byte{0x01} && out[24] == std::byte{0x0D}
            && out[25] == std::byte{0x3C},
          "the magic, the nonce and the hash low byte first, then the serial number");
    for(std::size_t n = 0; n < size; ++n) {
        if(D::parseAnswer(bytes.first(n))) {
            CHECKF(false, "%zu of %zu bytes is no answer", n, size);
            break;
        }
    }
    std::array<std::byte, D::answerMostBytes + 1> longer{};
    std::ranges::copy(bytes, longer.begin());
    CHECK(!D::parseAnswer(std::span{longer}.first(size + 1)), "a byte left over: no answer");
    auto other = out;
    other[7]   = std::byte{'?'};
    CHECK(!D::parseAnswer(std::span{other}.first(size)), "a question's magic: no answer");
    CHECK(!D::parseQuestion(bytes) && !D::parseAnswer(D::question(1)), "neither is the other");
    other                   = out;
    other[answerFixedBytes] = std::byte{33};   // a name longer than an answer carries
    CHECK(!D::parseAnswer(std::span{other}.first(size)), "a name longer than 32 bytes: no answer");
    other                            = out;
    other[answerFixedBytes + 1 + 14] = std::byte{129};   // the build stamp's length
    CHECK(!D::parseAnswer(std::span{other}.first(size)),
          "a build stamp longer than 128 bytes: no answer");
    D::Answer widest{};
    widest.name  = D::Name::of(std::string_view{"0123456789abcdef0123456789abcdef"});
    widest.build = D::Build::of(std::string(D::buildBytes, 'b'));
    CHECK(D::write(widest, out) == D::answerMostBytes,
          "the longest answer fills the buffer exactly");
}

void stream() {
    thereAndBack(W::StreamOpen{.session = 4}, "StreamOpen");
    thereAndBack(W::StreamAck{.position = 0xFFFF'FFFF'FFFF'FFFFULL}, "StreamAck");
    thereAndBack(
      W::Block{.at = ProbeTime{0}, .position = std::nullopt, .body = W::StreamOpened{.session = 4}},
      "StreamOpened");
    thereAndBack(W::Block{.at       = ProbeTime{1},
                          .position = std::nullopt,
                          .body     = W::TargetEvent{.what = TargetChange::resetSeen}},
                 "TargetEvent");
    thereAndBack(
      W::Block{
        .at       = ProbeTime{0xFFFF'FFFF'FFFFULL},
        .position = std::nullopt,
        .body     = W::SessionEvent{.session = 2,
                              .what    = SessionChange::resetBegin,
                              .client  = "kvasir_bench"}
    },
      "SessionEvent");
    for(auto const what :
        {SessionChange::flashBegin, SessionChange::flashEnd, SessionChange::flashFailed})
    {
        thereAndBack(
          W::Block{
            .at       = ProbeTime{2},
            .position = std::nullopt,
            .body
            = W::SessionEvent{.session = 4, .what = what, .client = std::string(Limit::name, 'f')}
        },
          "SessionEvent of a flashing, the client's name at its limit");
    }
    thereAndBack(
      W::Block{
        .at       = ProbeTime{2},
        .position = std::nullopt,
        .body     = W::ProbeRestart{.why = Restart::asked, .session = 0xFFFF}
    },
      "ProbeRestart, asked");
    thereAndBack(
      W::Block{
        .at       = ProbeTime{3},
        .position = std::nullopt,
        .body     = W::ProbeRestart{.why = Restart::update, .session = 0}
    },
      "ProbeRestart for an update");
}

void rttBlocks() {
    {
        W::RttData data{.ring = 7, .epoch = 0x1234'5678, .offset = 0xFFFF'FF00, .data = {}};
        data.data.assign(Limit::rttData, std::byte{0xA5});
        thereAndBack(
          W::Block{.at = ProbeTime{5}, .position = 0xFFFF'FFFF'FFFF'FFFFULL, .body = data},
          "RttData at its limit, at the last position there is");
        thereAndBack(W::Block{.at = ProbeTime{5}, .position = 0, .body = W::RttData{}},
                     "RttData, empty, the stream's first block");
    }
    thereAndBack(
      W::Block{
        .at       = ProbeTime{6},
        .position = 12,
        .body     = W::RttEvent{.what = RttChange::mark, .ring = 0, .bytes = 3}
    },
      "RttEvent");
    thereAndBack(
      W::Block{
        .at       = ProbeTime{7},
        .position = 40,
        .body     = W::RttLanded{.ring        = 1,
                              .staleOffset = 40,
                              .writeOffset = 7,
                              .size        = 4096,
                              .window      = ProbeTime{250}}
    },
      "RttLanded");
    thereAndBack(
      W::Block{
        .at       = ProbeTime{8},
        .position = 77,
        .body     = W::RttSession{.number = 9, .epoch = 0xFFFF'FFFE, .fenced = true}
    },
      "RttSession");
    thereAndBack(
      W::Block{
        .at       = ProbeTime{9},
        .position = 78,
        .body     = W::RttHeld{.length  = ProbeTime{0xFFFF'FFFF'FFFFULL},
                              .times   = 0xFFFF'FFFFU,
                              .ring    = 7,
                              .waiting = 4095,
                              .size    = 4096}
    },
      "RttHeld");
}

void profileBlocks() {
    W::ProfileCounts counts{.run = 3, .core = 1, .counts = {}};
    counts.counts.assign(Limit::profileCounts, PcCount{.pc = 0xFFFF'FFFEU, .count = 0x7FFF'FFFFU});
    thereAndBack(W::Block{.at = ProbeTime{9}, .position = std::nullopt, .body = counts},
                 "ProfileCounts at its limit");
    W::ProfileSamples samples{.run = 3, .core = 0, .took = Micros{480}, .pcs = {}};
    samples.pcs.assign(Limit::profileSamples, 0xFFFF'FFFFU);
    thereAndBack(W::Block{.at = ProbeTime{10}, .position = std::nullopt, .body = samples},
                 "ProfileSamples at its limit");
    W::ProfileEnded ended{.run    = 3,
                          .why    = ProfileEnd::timeUp,
                          .lasted = ProbeTime{5'000'000},
                          .cores  = {}};
    ended.cores.push_back(ProfileTotals{.core      = 0,
                                        .samples   = 0x0000'0100'0000'0000ULL,
                                        .none      = 7,
                                        .uncounted = 0,
                                        .failed    = 2});
    ended.cores.push_back(
      ProfileTotals{.core = 1, .samples = 5, .none = 5, .uncounted = 1, .failed = 0xFFFF'FFFFU});
    thereAndBack(W::Block{.at = ProbeTime{11}, .position = std::nullopt, .body = ended},
                 "ProfileEnded");
}

// How long the messages a probe sends often or by itself are on the wire, their frame's length counted: what grows here
// costs every client and the probe's buffers.
void sizes() {
    CHECKF(framed(W::Request{.tag = 1, .body = W::Health{}}).size() == 9,
           "a Health request: %zu bytes",
           framed(W::Request{.tag = 1, .body = W::Health{}}).size());
    W::ProbeHealth health{};
    health.stacks.resize(Limit::cores);
    auto const answered = framed(W::Answer{.tag = 1, .result = W::Reply{health}}).size();
    // the frame's length, the tag, there is a reply, which; the time; eight counts; the stacks' count, two of them
    CHECKF(answered == 4 + 4 + 1 + 1 + 8 + (8 * 4) + 4 + (2 * 8),
           "its answer: %zu bytes",
           answered);
    auto const held
      = framed(W::Block{.at = ProbeTime{0}, .position = 0, .body = W::RttHeld{}}).size();
    // the frame's length, the time, a position (there is one, its number), which; the stretch
    CHECKF(held == 4 + 8 + 1 + 8 + 1 + 8 + 4 + 1 + 4 + 4, "a RttHeld block: %zu bytes", held);
    auto const welcome = framed(W::Answer{.tag = 1, .result = W::Reply{W::Welcome{}}}).size();
    // session, serial, run, build's count, uptime, no freeing; the run's start: 2 + 4 + 1 + 4 + 4, no part, no time
    CHECKF(welcome == 4 + 4 + 1 + 1 + (2 + 4 + 4 + 4 + 8 + 1) + (1 + 1 + 4 + 1 + 4 + 4 + 4 + 1),
           "a Welcome without its texts: %zu bytes",
           welcome);
}

// one request and one block as their bytes, spelled out: the frame's length, then the members in order
void pinnedBytes() {
    CHECK(framed(W::Request{.tag = 0x0A0B'0C0D, .body = W::Halt{}})
            == bytes({5, 0, 0, 0, 0x0D, 0x0C, 0x0B, 0x0A, 4}),
          "a Halt: its tag, then the body's index (Halt is the fifth request)");
    CHECK(framed(W::Request{.tag = 1, .body = W::Hello{.client = "ab"}})
            == bytes({11, 0, 0, 0, 1, 0, 0, 0, 0, 2, 0, 0, 0, 'a', 'b'}),
          "a Hello: tag, index 0, the name's count in 32 bits and its bytes");
    CHECK(framed(W::Block{.at       = ProbeTime{0x0102},
                          .position = 7,
                          .body     = W::TargetEvent{.what = TargetChange::linkLost}})
            == bytes({19, 0, 0, 0, 0x02, 0x01, 0, 0, 0, 0, 0, 0, 1, 7, 0, 0, 0, 0, 0, 0, 0, 0, 1}),
          "a block: its time (64 bits of microseconds), a position there, index 0, the change");
    CHECK(
      framed(W::Answer{.tag = 2, .result = std::unexpected{Refusal{.why = Failure::busy, .at = 5}}})
        == bytes({7, 0, 0, 0, 2, 0, 0, 0, 0, 3, 5}),
      "a refusal: tag, no reply (0), why, at");
    CHECK(framed(W::Answer{.tag = 3, .result = W::Reply{W::Done{}}})
            == bytes({6, 0, 0, 0, 3, 0, 0, 0, 1, 0}),
          "a Done: tag, a reply (1), its index 0");
}

void frames() {
    // two frames in one buffer come out one at a time
    std::vector<std::byte> two;
    W::Request const       first{.tag = 1, .body = W::Halt{}};
    W::Request const       second{.tag = 2, .body = W::ReadRegisters{.which = 1}};
    CHECK(Frame::append(two, first) && Frame::append(two, second), "two frames appended");
    W::Request got{};
    auto const a = Frame::take(two, got);
    CHECK(a.has_value() && got == first, "the first");
    if(a) {
        auto const b = Frame::take(std::span{two}.subspan(*a), got);
        CHECK(b.has_value() && got == second && *a + *b == two.size(), "then the second");
    }

    // a length over the limit is not this protocol, whatever follows
    std::vector<std::byte> const longer{std::byte{0x01},
                                        std::byte{0x18},
                                        std::byte{0},
                                        std::byte{0}};
    CHECK(Frame::take(longer, got).error().kind == aglio::TakeErrorKind::tooLong,
          "a body of 6145 bytes: too long");
    std::vector<std::byte> const atLimit{std::byte{0x00},
                                         std::byte{0x18},
                                         std::byte{0},
                                         std::byte{0}};
    CHECK(Frame::take(atLimit, got).error()
            == (aglio::TakeError{.kind = aglio::TakeErrorKind::needMore, .wanted = 4 + 6144}),
          "one of 6144: wait for it, the whole frame");

    // a body that is not the message: a variant index nobody has, bytes left over, bytes missing
    auto bad = framed(first);
    bad[8]   = std::byte{0xEE};   // after the length and the tag: the request's kind
    CHECK(Frame::take(bad, got).error().kind == aglio::TakeErrorKind::malformed,
          "an unknown request");
    auto over = framed(first);
    over.push_back(std::byte{0});
    over[0] = static_cast<std::byte>(std::to_integer<unsigned>(over[0]) + 1U);
    CHECK(Frame::take(over, got).error().kind == aglio::TakeErrorKind::malformed,
          "a byte more than the message has");
    auto under = framed(second);
    under.pop_back();
    under[0] = static_cast<std::byte>(std::to_integer<unsigned>(under[0]) - 1U);
    CHECK(Frame::take(under, got).error().kind == aglio::TakeErrorKind::malformed,
          "a byte less than the message needs");
    // garbage in front of a frame is not skipped: a reliable stream that brings it is not this protocol
    auto behind = framed(first);
    behind.insert(behind.begin(), std::byte{0xEE});
    CHECK(!Frame::take(behind, got).has_value(), "a byte in front of a frame: no frame");

    // an answer is not a request
    auto const answer = framed(W::Answer{.tag = 1, .result = W::Reply{W::Welcome{}}});
    W::Block   block{};
    CHECK(!Frame::take(answer, block).has_value(), "an answer read as a block does not parse");

    // what does not fit a frame is not sent
    W::Access tooMuch{};
    tooMuch.data.assign(Limit::frameBody, std::byte{0});
    std::vector<std::byte> out{std::byte{0x77}};
    CHECK(!Frame::append(out, W::Request{.tag = 1, .body = tooMuch}),
          "a body over the limit: refused");
    CHECK(out.size() == 1 && out[0] == std::byte{0x77}, "and the buffer as it was");
}

}   // namespace

int main() {
    preamble();
    requests();
    answers();
    searchMessages();
    stream();
    rttBlocks();
    profileBlocks();
    frames();
    pinnedBytes();
    sizes();
    hashedText();
    return uc_log::test::report();
}
