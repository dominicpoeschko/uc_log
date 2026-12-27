// The TUI's target inspectors: map symbols (lld and GNU ld), the record decoders, and the worker
// against a fake target - what kvasir_bench.py crash/ub/stack/trace/peek/profile/panic read; the profile through a
// fake transport's ProfileStart / ProfilePoll / ProfileStop.
#include "support/Check.hpp"
#include "support/FakeTargetPort.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/HaltCapture.hpp"
#include "uc_log/printer/MapFacts.hpp"
#include "uc_log/printer/MapSymbols.hpp"
#include "uc_log/printer/Profile.hpp"
#include "uc_log/printer/TargetInspector.hpp"
#include "uc_log/printer/TargetOp.hpp"
#include "uc_log/printer/TargetRecords.hpp"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>

using namespace uc_log::printer;

// the shape of a real lld map
static constexpr char const* lldMap
  = "     VMA      LMA     Size Align Out     In      Symbol\n"
    "10000000 10000000     1a18     4 .text\n"
    "100001c4 100001c4       24     4         "
    "x.lto.o:(.text._ZN6Kvasir4Nvic11DefaultIsrs5onIsrEv)\n"
    "100001c4 100001c4        0     1                 $t\n"
    "100001c5 100001c5       24     1                 Kvasir::Nvic::DefaultIsrs::onIsr()\n"
    "100001e8 100001e8      424     4         x.lto.o:(.text.ResetISR)\n"
    "100001e9 100001e9      424     1                 ResetISR\n"
    "10000149 10000149       12     1                 Kvasir::Panic::raise(Kvasir::Panic::Cause)\n"
    "1000a878 1000a878        c     4                 Kvasir::Trace::Ring<X, 4u, Y>::descriptor\n"
    "1000a884 1000a884       17     1                 Kvasir::Trace::Ring<X, 4u, Y>::layout\n"
    "20000000 20000000     1020     4 .stack\n"
    "20000000 20000000        0     1         _LINKER_INTERN_stack_start_ = .\n"
    "20000020 20000020     1000     1         . = . + (cmake_min_stack_size)\n"
    "20000040 20000040        0     1         _LINKER_INTERN_stack_end_ = .\n"
    "20000040 20000040        0     1 .stack1\n"
    "20000040 20000040        0     1         _LINKER_INTERN_stack1_start_ = .\n"
    "20000040 20000040        0     1         _LINKER_INTERN_stack1_end_ = .\n"
    "20000100 20000100      100     4 .bss\n"
    "20000100 20000100        8     1                 Kvasir::Ubsan::ubsanReports\n"
    "20000108 20000108        4     1                 counter\n"
    "2000010c 2000010c       24     1                 Kvasir::Trace::Ring<X, 4u, Y>::storage\n"
    "200012b4 200012b4     804c     4 .noInit\n"
    "200012b4 200012b4       28     1                 Kvasir::Panic::lastPanic\n"
    "200012e0 200012e0       90     1                 Kvasir::Fault::lastFault\n"
    "20009300 20009300        0     1 _LINKER_stack_start_ = _LINKER_INTERN_stack_start_\n"
    "20009300 20009300        0     1 _LINKER_stack_end_ = _LINKER_INTERN_stack_end_\n"
    "20009300 20009300        0     1 _LINKER_stack1_start_ = c ? a : b\n";

namespace {

void mapTests() {
    std::istringstream in{lldMap};
    auto const         m = MapSymbols::parse(in);
    CHECK(m.fromLld(), "lld map recognised");
    CHECK(m.find("$t") == nullptr, "mapping symbols left out");
    auto const* reset = m.find("ResetISR");
    CHECK(reset && reset->code && reset->start() == 0x100001e8U && reset->size == 0x424,
          "ResetISR");
    auto const* fault = m.find("Kvasir::Fault::lastFault");
    CHECK(fault && !fault->code && fault->address == 0x200012e0U && fault->size == 0x90,
          "lastFault: address and size");
    CHECK(m.value("_LINKER_stack_start_") == 0x20000000U, "stack start through the alias");
    CHECK(m.value("_LINKER_stack_end_") == 0x20000040U, "stack end: `= .` gives the VMA");
    CHECK(!m.value("_LINKER_stack1_start_"), "a conditional assignment has no value");
    CHECK(m.describe(0x100001e9U + 0x10) == "ResetISR+0x10", "describe with offset");
    CHECK(m.describe(0x100001c5U) == "Kvasir::Nvic::DefaultIsrs::onIsr()", "describe a start");
    CHECK(m.describe(0x20000100U).empty(), "data is no function");
    CHECK(m.describe(0x10000000U).empty(), "before every function");

    // GNU ld: sizes from the input-section line
    std::istringstream gnu{
      "Linker script and memory map\n"
      ".bss            0x20000000      0x100\n"
      " .bss._ZN6Kvasir5Ubsan12ubsanReportsE\n"
      "                0x20000010        0x8 main.o\n"
      "                0x20000010                Kvasir::Ubsan::ubsanReports\n"
      ".text           0x10000000     0x1000\n"
      " .text.main     0x10000100       0x40 main.o\n"
      "                0x10000101                main\n"};
    auto const g = MapSymbols::parse(gnu);
    CHECK(!g.fromLld(), "GNU ld map");
    auto const* ub = g.find("Kvasir::Ubsan::ubsanReports");
    CHECK(ub && ub->address == 0x20000010U && ub->size == 8 && !ub->code, "GNU ld: data symbol");
    auto const* main = g.find("main");
    CHECK(main && main->code && main->size == 0x40, "GNU ld: function");
    CHECK(g.describe(0x10000110U) == "main+0x10", "GNU ld: describe");
}

std::vector<std::byte> words(std::initializer_list<std::uint32_t> ws) {
    std::vector<std::byte> out;
    for(auto w : ws) {
        for(int i = 0; i != 4; ++i) {
            out.push_back(static_cast<std::byte>((w >> (8 * i)) & 0xFF));
        }
    }
    return out;
}

// A Kvasir::Persistent record as the firmware stores it: id, the value, zlib's crc32.
std::vector<std::byte> persistent(std::uint32_t                     id,
                                  std::vector<std::uint32_t> const& value) {
    std::vector<std::byte> out;
    auto const             put = [&](std::uint32_t w) {
        for(int i = 0; i != 4; ++i) {
            out.push_back(static_cast<std::byte>((w >> (8 * i)) & 0xFF));
        }
    };
    put(id);
    for(auto w : value) { put(w); }
    put(crc32(out));
    return out;
}

// Fault::FullRecord's 33 words with the frame, EXC_RETURN, flags and CFSR given, the rest 0
std::vector<std::uint32_t> fullFault(std::uint32_t count,
                                     std::uint32_t flags,
                                     std::uint32_t pc,
                                     std::uint32_t lr,
                                     std::uint32_t xpsr,
                                     std::uint32_t excReturn,
                                     std::uint32_t cfsr) {
    std::vector<std::uint32_t> w(33, 0U);
    w[0]  = count;
    w[1]  = flags;
    w[2]  = 1;   // r0..r3, r12
    w[3]  = 2;
    w[4]  = 3;
    w[5]  = 4;
    w[6]  = 12;
    w[7]  = lr;
    w[8]  = pc;
    w[9]  = xpsr;
    w[18] = excReturn;
    w[22] = 0x2000'0ff0U;   // sp
    w[23] = cfsr;
    return w;
}

void recordTests() {
    using namespace records;
    auto const raw = persistent(
      faultId,
      fullFault(2, Fault::frameValid | 1U << 8U, 0x1001, 0x2001, 0x3, 0xFFFFFFF9, 1U << 25U));
    auto const f = decodeFault(raw);
    CHECK(f && f->count == 2 && f->pc == 0x1001 && f->lr == 0x2001 && f->r[3] == 4 && f->r12 == 12
            && f->exception() == 3 && f->core() == 1 && f->hasFrame() && f->excReturn == 0xFFFFFFF9U
            && f->sp == 0x2000'0ff0U && cfsrText(f->cfsr) == "DIVBYZERO",
          "fault record");
    CHECK(raw.size() == faultSize && faultSize == 140U, "fault record: 35 words");
    bool everyFlipRejected = true;
    for(std::size_t bit = 0; bit != 8 * raw.size(); ++bit) {
        auto flipped = raw;
        flipped[bit / 8] ^= static_cast<std::byte>(1U << (bit % 8));
        if(decodeFault(flipped)) { everyFlipRejected = false; }
    }
    CHECK(everyFlipRejected, "fault record: every flipped bit rejected (id, value, CRC)");
    CHECK(!decodeFault(persistent(panicId, fullFault(1, 0, 0, 0, 0, 0, 0))), "another id: none");
    CHECK(!decodeFault(std::span{raw}.first(raw.size() - 4)), "cut short: none");
    auto const noFrame = decodeFault(persistent(faultId, fullFault(1, 0, 0, 0, 0, 0, 1U << 4U)));
    CHECK(noFrame && !noFrame->hasFrame() && cfsrText(noFrame->cfsr) == "MSTKERR"
            && cfsrText(0) == "-",
          "fault record without a frame");
    auto const p
      = decodePanic(persistent(panicId, {1, 5, 0x10000101, 21, 1, 0x20000ff0, 0x80000007, 2}));
    CHECK(p && p->causeName() == "unhandled interrupt" && p->detail == 21U && p->core == 1
            && p->sp == 0x20000ff0U && p->site() == 0x100000FEU && p->timeUs() == 0x2'8000'0007ULL,
          "panic record");
    auto const p0 = decodePanic(persistent(panicId, {1, 0, 0, 0, 0, 0, 0, 0}));
    CHECK(p0 && p0->detail == 0 && !p0->site() && p0->causeName() == "assertion",
          "panic record, no site");
    CHECK(uc_log::test::need(decodePanic(persistent(panicId, {1, 42, 0, 0, 0, 0, 0, 0})),
                             "a panic record")
              .causeName()
            == "cause 42",
          "unknown cause");
    auto badPanic = persistent(panicId, {1, 5, 0x10000101, 21, 0, 0, 0, 0});
    badPanic[12] ^= std::byte{1};
    CHECK(!decodePanic(badPanic), "panic record with a bad CRC: none");
    CHECK(exceptionName(3) == "HardFault" && exceptionName(16 + 5) == "IRQ 5", "exception names");

    auto const s = stackUse(words({0x55AA55AA, stackPattern, stackPattern, 7, 8}));
    CHECK(s && s->size == 20 && s->never == 8 && s->used == 8, "stack: sentinel, 2 free, 2 used");
    CHECK(!stackUse(words({1, 2, 3})), "stack not painted");

    // today's ring: the descriptor (magic, fields | capacity << 16, layout address) and the storage (count, records)
    auto const descriptor = words({traceMagic, (4U << 16) | 2U, 0x1000a884});
    auto       storage    = words({6, 10, 11, 20, 21, 30, 31, 40, 41});
    auto const h          = decodeRing(descriptor, storage);
    CHECK(h && h->fields == 2 && h->capacity == 4 && h->count == 6 && h->layout == 0x1000a884U
            && h->storageSize() == 36,
          "ring: descriptor + storage");
    // count 6, capacity 4: records 2..5 kept, in slots 2,3,0,1
    auto rows = decodeRingRows(storage, uc_log::test::need(h, "the ring"), 6);
    CHECK(rows.size() == 4 && rows.front().index == 2 && rows.front().values[0] == 30
            && rows.back().index == 5 && rows.back().values[1] == 21,
          "ring rows oldest first");
    rows = decodeRingRows(storage, uc_log::test::need(h, "the ring"), 8);
    CHECK(rows.size() == 2 && rows.front().index == 4, "rows overwritten while reading dropped");
    CHECK(!decodeRing(words({0, (4U << 16) | 2U, 0x1000a884}), storage),
          "descriptor without magic: none");
    CHECK(!decodeRing(descriptor, words({6, 10, 11})), "storage shorter than the records: none");
    CHECK(!decodeRing(words({traceMagic, 4U << 16, 0x1000a884}), storage), "no fields: none");
    CHECK(!decodeRing({}, storage), "storage without its descriptor: none");
    auto const layout = decodeRingLayout(std::as_bytes(std::span{"button:us,level\0junk"}));
    CHECK(layout.name == "button" && layout.fields.size() == 2 && layout.fields[1] == "level",
          "ring layout");
}

// A target of words; halt, go and the registers through core(), DHCSR refused as the reader does.
struct FakeTarget {
    std::mutex                             mutex;
    std::map<std::uint32_t, std::byte>     bytes;
    std::map<std::uint32_t, std::uint32_t> regs;   // J-Link register indices
    bool                                   halted{};
    std::atomic<int>                       calls{0};
    std::atomic<int>                       ramWrites{0};

    void put(std::uint32_t              address,
             std::span<std::byte const> data) {
        std::scoped_lock<std::mutex> const lock{mutex};
        for(auto b : data) { bytes[address++] = b; }
    }

    std::uint32_t word(std::uint32_t address) {
        std::uint32_t v{};
        for(std::uint32_t i = 0; i != 4; ++i) {
            v |= std::to_integer<std::uint32_t>(bytes[address + i]) << (8 * i);
        }
        return v;
    }

    std::uint32_t read(std::uint32_t address) {
        std::scoped_lock<std::mutex> const lock{mutex};
        return word(address);
    }

    void setWord(std::uint32_t address,
                 std::uint32_t v) {
        for(std::uint32_t i = 0; i != 4; ++i) {
            bytes[address + i] = static_cast<std::byte>(v >> (8 * i));
        }
    }

    // what the reader's queue does with the inspector's batches: memory ops while the core runs, core ops
    uc_log::printer::TargetPort::Result access(std::span<TargetOp const> ops) {
        namespace to = uc_log::printer::target_op;
        if(!ops.empty() && !std::holds_alternative<to::Read>(ops.front())
           && !std::holds_alternative<to::WriteWord>(ops.front()))
        {
            return core(ops);
        }
        std::scoped_lock<std::mutex> const lock{mutex};
        ++calls;
        std::vector<std::vector<std::byte>> out;
        for(auto const& op : ops) {
            auto const* w = std::get_if<to::WriteWord>(&op);
            auto const* r = std::get_if<to::Read>(&op);
            if(w == nullptr && r == nullptr) {
                return std::unexpected{std::string{"a core op in a memory batch"}};
            }
            auto const address = w != nullptr ? w->address : r->address;
            if(w != nullptr) {
                if(address == 0xE000EDF0U) {
                    return std::unexpected{std::string{"DHCSR is the probe's"}};
                }
                if((address >> 28) == 2U) { ++ramWrites; }
                setWord(address, w->value);
            }
            std::vector<std::byte> d;
            auto const             n = w != nullptr ? 4U : r->size;
            for(std::uint32_t i = 0; i != n; ++i) { d.push_back(bytes[address + i]); }
            out.push_back(std::move(d));
        }
        return out;
    }

    uc_log::printer::TargetPort::Result core(std::span<TargetOp const> ops) {
        namespace to = uc_log::printer::target_op;
        std::scoped_lock<std::mutex> const  lock{mutex};
        std::vector<std::vector<std::byte>> out;
        for(auto const& op : ops) {
            std::vector<std::byte> d;
            if(std::holds_alternative<to::Halt>(op) || std::holds_alternative<to::Go>(op)) {
                halted = std::holds_alternative<to::Halt>(op);
                d.push_back(std::byte{halted ? std::uint8_t{1} : std::uint8_t{0}});
            } else if(!halted) {
                return std::unexpected{std::string{"the core runs: halt it first"}};
            } else if(std::holds_alternative<to::ReadRegisters>(op)) {
                for(std::uint32_t r = 0; r != uc_log::printer::cortex_m::coreRegisterCount; ++r) {
                    uc_log::printer::appendLe32(d, regs[r]);
                }
            } else if(auto const* w = std::get_if<to::WriteRegister>(&op)) {
                regs[w->index] = w->value;
            } else {
                return std::unexpected{std::string{"not a core op"}};
            }
            out.push_back(std::move(d));
        }
        return out;
    }
};

// within 3 s of the virtual time, or `tries` x 10 ms
template<typename F>
bool eventually(F&& f,
                int tries = 300) {
    for(int i = 0; i != tries; ++i) {
        if(f()) { return true; }
        uc_log::printer::Clock::sleep_for(std::chrono::milliseconds{10});
    }
    return false;
}

void symbolMatchTests() {
    CHECK(symbolLeaf("Kvasir::Fault::lastFault") == "lastFault", "leaf: after the last ::");
    CHECK(symbolLeaf("counter") == "counter", "leaf: a name without scope");
    CHECK(symbolLeaf("f(A::B)::count") == "count", "leaf: a function's static");
    CHECK(symbolLeaf("Ring<A::B, 4u>::storage") == "storage", "leaf: :: in template arguments");
    CHECK(symbolLeaf("Holder<A::B>") == "Holder<A::B>", "leaf: only :: in template arguments");
    CHECK(symbolLeaf("A::") == "A::", "leaf: never empty");

    auto const rank
      = [](std::string_view query, std::string_view name) { return SymbolQuery{query}.rank(name); };
    CHECK(rank("lastfault", "Kvasir::Fault::lastFault") == 0U, "rank: the last component");
    CHECK(rank("last", "Kvasir::Fault::lastFault") == 1U, "rank: it starts with the text");
    CHECK(rank("fault", "Kvasir::Panic::lastFault") == 2U, "rank: a camelCase word of it");
    CHECK(rank("fault", "a::last_fault") == 2U, "rank: a snake_case word of it");
    CHECK(rank("ault", "a::lastFault") == 3U, "rank: inside it");
    CHECK(rank("fault", "Kvasir::Fault::record") == 4U, "rank: a scope starts with the text");
    CHECK(rank("i2c", "enchantum::values<Kvasir::I2C::Answer>") == 4U
            && rank("nswer", "enchantum::values<Kvasir::I2C::Answer>") == 5U,
          "rank: the last component's template arguments count as scope");
    CHECK(rank("values", "enchantum::values<Kvasir::I2C::Answer>") == 0U
            && rank("count", "f(int)::count") == 0U,
          "rank: its own name is the name before them");
    CHECK(rank("asir", "Kvasir::Fault::record") == 5U, "rank: somewhere in a scope");
    CHECK(rank("^Kv.*rec", "Kvasir::Fault::record") == 6U, "rank: only as a regex");
    CHECK(!rank("xyz", "Kvasir::Fault::record"), "rank: no match");
    CHECK(!rank("", "counter") && !rank(" ", "counter"), "rank: no term matches nothing");
    CHECK(rank("fault last", "Kvasir::Fault::lastFault") == 3U, "rank: the terms' ranks add up");
    CHECK(!rank("fault xyz", "Kvasir::Fault::lastFault"), "rank: one term missing is no match");
    CHECK(rank("f(int", "f(int)::count") == 4U, "rank: a broken regex is still plain text");
    CHECK(rank("(anonymous", "(anonymous namespace)::x") == 4U, "rank: text first, regex second");
    CHECK(SymbolQuery{"Fault  LAST"}.literals() == (std::vector<std::string>{"fault", "last"}),
          "literals: the terms in lower case");
}

void inspectorTests() {
    auto const dir
      = std::filesystem::temp_directory_path() / ("uc_log_inspector_" + std::to_string(::getpid()));
    std::filesystem::create_directories(dir);
    auto const mapPath = (dir / "fw.map").string();
    { std::ofstream{mapPath} << lldMap; }
    uc_log::printer::MapFacts mapFacts{mapPath};
    FakeTarget                target;
    // a probe round trip: the virtual time moves only while the threads wait
    uc_log::test::FakeTargetPort port{[&](std::span<TargetOp const> ops) {
        uc_log::printer::Clock::sleep_for(std::chrono::milliseconds{1});
        return target.access(ops);
    }};
    using namespace records;
    target.put(0x20000100U, words({3, 0x100001e9U + 0x20}));   // ubsanReports
    target.put(
      0x200012e0U,
      persistent(
        faultId,
        fullFault(1, Fault::frameValid, 0x100001c5U + 4, 0x100001e9U, 0x21000003, 0xFFFFFFF9, 0)));
    target.put(0x200012b4U, persistent(panicId, {1, 0, 0x100001e9U + 6, 0, 0, 0, 0, 0}));
    // the stack: 0x20000000..0x20000040, sentinel + 9 painted + 6 used
    target.put(0x20000000U,
               words({0x55AA55AA,
                      stackPattern,
                      stackPattern,
                      stackPattern,
                      stackPattern,
                      stackPattern,
                      stackPattern,
                      stackPattern,
                      stackPattern,
                      stackPattern,
                      1,
                      2,
                      3,
                      4,
                      5,
                      6}));
    // the ring: its descriptor (2 fields, capacity 4, the layout in flash) and the storage (3 records)
    target.put(0x1000a878U, words({traceMagic, (4U << 16) | 2U, 0x1000a884U}));
    target.put(0x2000010cU, words({3, 100, 1, 110, 0, 125, 1, 0, 0}));
    target.put(0x1000a884U, std::as_bytes(std::span{"button:us,level"}));
    target.put(0x20000108U, words({41}));   // counter

    std::atomic<int>         changes{0};
    std::mutex               notesMutex;
    std::vector<std::string> notes;
    TargetInspector          inspector{
      TargetInspector::Hooks{.target  = &port,
                             .map     = [&] { return mapFacts.get()->map; },
                             .changed = [&] { ++changes; },
                             .note =
                               [&](std::string_view line) {
                                   std::scoped_lock<std::mutex> const lock{notesMutex};
                                   notes.emplace_back(line);
                               }}
    };

    CHECK(eventually([&] {
              auto const s = inspector.snapshot();
              return s.ubsan && s.fault && s.panic && !s.stacks.empty() && s.stacks[0].use;
          }),
          "ub, records and stack read at start");
    auto s = inspector.snapshot();
    CHECK(s.mapError.empty() && s.lldMap, "map read");
    CHECK(uc_log::test::need(s.ubsan, "the ub record").count == 3
            && s.ubsanWhere == "ResetISR+0x20",
          "ub count and where");
    CHECK(uc_log::test::need(s.fault, "the fault record").count == 1
            && s.faultPc == "Kvasir::Nvic::DefaultIsrs::onIsr()+0x4" && s.faultLr == "ResetISR",
          "fault record symbolised");
    CHECK(uc_log::test::need(s.panic, "the panic record").causeName() == "assertion"
            && s.panicSite == "ResetISR+0x4",
          "panic site");
    CHECK(s.stacks.size() == 1 && uc_log::test::need(s.stacks[0].use, "the stack use").size == 64
            && uc_log::test::need(s.stacks[0].use, "the stack use").used == 24
            && uc_log::test::need(s.stacks[0].use, "the stack use").never == 36,
          "stack use (core 1's empty stack left out)");
    CHECK(s.rings.size() == 1 && s.rings[0].rows.empty(), "rings not read off their page");

    inspector.setPage(TargetInspector::Page::trace);
    CHECK(eventually([&] { return !inspector.snapshot().rings[0].rows.empty(); }), "ring read");
    s = inspector.snapshot();
    CHECK(s.rings[0].name == "button" && s.rings[0].fields.size() == 2 && s.rings[0].count == 3
            && s.rings[0].rows.size() == 3 && s.rings[0].rows[2].values[0] == 125,
          "ring decoded");

    auto const names = [&](std::string const& query, std::size_t max = 10) {
        std::vector<std::string> out;
        for(auto const& c : inspector.completions(query, max).best) { out.push_back(c.name); }
        return out;
    };
    using Names = std::vector<std::string>;
    CHECK((inspector.completions("count", 10).best
           == std::vector<TargetInspector::Completion>{
             {"counter", 0x20000108U, 4}
    }),
          "completions: a data symbol with its address and size");
    CHECK(names("last") == (Names{"Kvasir::Fault::lastFault", "Kvasir::Panic::lastPanic"}),
          "completions: both that match, by name where the rank is the same");
    CHECK(names("panic last") == Names{"Kvasir::Panic::lastPanic"},
          "completions: every term has to match, in any order");
    CHECK(names("fault") == Names{"Kvasir::Fault::lastFault"},
          "completions: a word of the last component, without case");
    CHECK(names("kvasir").size() == 6 && names("kvasir").front() == "Kvasir::Fault::lastFault",
          "completions: all data symbols of a namespace, the shortest name first");
    CHECK(names("kvasir", 2).size() == 2 && inspector.completions("kvasir", 2).total == 6,
          "completions: cut to the best, the total still told");
    CHECK(names("st").front() == "Kvasir::Trace::Ring<X, 4u, Y>::storage",
          "completions: the name that starts with the text before those that hold it");
    CHECK(names("cou.*er") == Names{"counter"}, "completions: a regex");
    CHECK(names("ResetISR").empty() && names("onIsr").empty(), "completions: no functions");
    CHECK(names("").empty() && names("  ").empty(), "completions: nothing typed, nothing listed");
    CHECK(names("Kvasir::Trace::Ring<X, 4u, Y>::storage")
            == Names{"Kvasir::Trace::Ring<X, 4u, Y>::storage"},
          "completions: a whole name with spaces and brackets finds itself");
    CHECK(inspector.addWatch("cou.*er").empty(), "watch by regex");
    CHECK(!inspector.addWatch("Kvasir").empty(), "an ambiguous watch is refused");
    CHECK(inspector.addWatch("Kvasir::Panic::lastPanic").empty()
            && inspector.snapshot().watches.size() == 2,
          "a second watch by its exact name");
    inspector.removeWatch(std::string{"Kvasir::Panic::lastPanic"});
    inspector.removeWatch(std::string{"not watched"});
    CHECK(inspector.snapshot().watches.size() == 1
            && inspector.snapshot().watches[0].name == "counter",
          "a watch removed by its name");
    inspector.setPage(TargetInspector::Page::watch);
    CHECK(eventually([&] {
              auto const w = inspector.snapshot().watches;
              return w.size() == 1 && records::word(w[0].value, 0) == 41;
          }),
          "watch read");
    target.put(0x20000108U, words({42}));
    CHECK(eventually([&] {
              auto const w = inspector.snapshot().watches;
              return records::word(w[0].value, 0) == 42 && w[0].changes == 1;
          }),
          "watch sees a change");

    // panic: halt, R0 = cause, xPSR without IT/ICI, PC = raise, resume
    target.regs[16] = 0x0100'2800U;   // a halt inside an IT block
    target.regs[15] = 0x1000'01f0U;   // ... at this PC
    inspector.raisePanic(2);
    CHECK(eventually([&] { return !inspector.snapshot().panicRaise.empty(); }), "raise done");
    s = inspector.snapshot();
    CHECK(s.panicRaise.starts_with("raise(stack smash)"), s.panicRaise.c_str());
    CHECK(target.regs[0] == 2 && target.regs[15] == 0x10000148U && target.regs[16] == 0x0100'0000U
            && !target.halted,
          "panic registers written, core resumed");
    CHECK(target.regs[14] == 0x1000'01f3U, "LR = a call from the halted PC: the record's site");

    // a captured halt (an Armv6-M core: no fault registers), its text the message scripts read
    uc_log::printer::HaltCapture const halt{
      .pc    = 0x1000'01f0U,
      .lr    = 0x1000'01c9U,
      .sp    = 0x2000'0030U,
      .xpsr  = 0x2100'0003U,
      .msp   = 0x2000'0030U,
      .psp   = 0,
      .stack = {0x1U, 0x1000'01edU, std::nullopt}
    };
    CHECK(halt.text()
            == "core halted: pc=0x100001f0 lr=0x100001c9 sp=0x20000030 xpsr=0x21000003 "
               "msp=0x20000030 psp=0x00000000 exception=3 stack: 00000001 100001ed ????????",
          "the halt's text, byte for byte the reader's message");
    inspector.noteHalt(halt);
    s = inspector.snapshot();
    CHECK(s.halt && s.halt->capture.exception() == 3 && s.halt->pcWhere == "ResetISR+0x8"
            && s.halt->codeWords.size() == 1 && s.halt->codeWords[0].offset == 4,
          "halt noted and symbolised");
    // a mainline core's fault registers: in the text (an unreadable one as ????????) and the readable ones by name
    auto mainline  = halt;
    mainline.fault = uc_log::printer::HaltCapture::FaultRegisters{.cfsr  = 0x0000'0100U,
                                                                  .hfsr  = 0x4000'0000U,
                                                                  .mmfar = std::nullopt,
                                                                  .bfar  = 0xE000'ED38U};
    CHECK(mainline.text()
            == "core halted: pc=0x100001f0 lr=0x100001c9 sp=0x20000030 xpsr=0x21000003 "
               "msp=0x20000030 psp=0x00000000 exception=3 cfsr=0x00000100 hfsr=0x40000000 "
               "mmfar=???????? bfar=0xe000ed38 stack: 00000001 100001ed ????????",
          "the fault registers' text");
    auto const named = mainline.registers();
    CHECK(named.size() == 9 && named[6].first == "cfsr" && named[7].first == "hfsr"
            && named[8].first == "bfar" && named[8].second == 0xE000'ED38U,
          "the readable registers by name, in the text's order");

    // clear: refused while the core is halted; then the two id words go and nothing else, what the
    // records held is said, the halt's capture is forgotten
    auto const cleared = [&](std::string_view outcome) {
        return eventually([&] { return inspector.snapshot().recordsCleared.starts_with(outcome); });
    };
    inspector.clearRecords(true);
    CHECK(cleared("not cleared: halted"), "a halted core's records are not cleared");
    uc_log::printer::Clock::sleep_for(std::chrono::milliseconds{250});
    CHECK(target.read(0x200012e0U) == faultId && target.read(0x200012b4U) == panicId
            && target.ramWrites == 0 && inspector.snapshot().halt.has_value(),
          "refused: nothing written, the halt's capture kept");
    inspector.clearRecords(false);
    CHECK(cleared("2 record(s) cleared"), "both records cleared");
    CHECK(eventually([&] {
              auto const c = inspector.snapshot();
              return !c.fault && !c.panic;
          }),
          "the snapshot has no record after the clear");
    CHECK(target.read(0x200012e0U) == 0 && target.read(0x200012b4U) == 0, "both id words are 0");
    // the value words behind the ids: the fault's count (word 1) and pc (word 9), the panic's pc (word 3)
    CHECK(target.read(0x200012e4U) == 1 && target.read(0x20001304U) == 0x100001c5U + 4
            && target.read(0x200012c0U) == 0x100001e9U + 6 && target.ramWrites == 2,
          "only the two id words were written");
    CHECK(!inspector.snapshot().halt, "the halt's capture is forgotten with the records");
    {
        std::scoped_lock<std::mutex> const lock{notesMutex};
        CHECK(notes.size() == 2
                && notes[0].starts_with("fault record cleared from the TUI: 1 fault(s), the "
                                        "first in HardFault on core 0, pc=0x100001c9 "
                                        "Kvasir::Nvic::DefaultIsrs::onIsr()+0x4 lr=0x100001e9 "
                                        "ResetISR")
                && notes[1].starts_with("panic record cleared from the TUI: 1 panic(s), the "
                                        "first: assertion, site=0x100001ec ResetISR+0x4"),
              notes.empty() ? "no note" : (notes[0] + " / " + notes.back()).c_str());
    }
    // a word that is no record's id is not a record (the map of another image): left alone
    target.put(0x200012e0U, words({0x12345678U}));
    target.put(0x200012b4U, persistent(panicId, {3, 1, 0, 0, 0, 0, 0, 0}));
    inspector.clearRecords(false);
    CHECK(cleared("1 record(s) cleared"), "the panic record alone cleared");
    CHECK(target.read(0x200012e0U) == 0x12345678U && target.read(0x200012b4U) == 0
            && target.ramWrites == 3,
          "a word that is no record is not written");
    inspector.clearRecords(false);
    CHECK(cleared("nothing to clear"), "no record: said so");
    CHECK(target.ramWrites == 3, "nothing written");

    // a rebuilt image: the map moves the counter
    {
        std::string text{lldMap};
        text.replace(text.find("20000108 20000108"), 17, "20000104 20000104");
        uc_log::printer::Clock::sleep_for(std::chrono::milliseconds{20});
        std::ofstream{mapPath} << text;
        // a second after the rewrite's own time stamp (not the real clock's now): differs from the first map's
        std::filesystem::last_write_time(mapPath,
                                         std::filesystem::last_write_time(mapPath)
                                           + std::chrono::seconds{1});
    }
    CHECK(eventually([&] { return inspector.snapshot().watches[0].address == 0x20000104U; }),
          "watch follows the map");
    std::filesystem::remove_all(dir);
}

// A transport's profile as the inspector meets it: begun by a ProfileStart, running for `pollsRunning` polls, until a
// ProfileStop, for ever, or gone with its session; then ended with the same counts for each core asked (none named:
// core 0) - 6 in ResetISR, 2 in onIsr(), 1 in no function, 1 without an address. Memory reads answer zeros. Every
// profile op is counted, and a poll behind the end; `onEnd` runs in the poll that answers the end.
struct ProfileTransport {
    enum class Ends : std::uint8_t { afterPolls, whenStopped, never, withItsSession };

    std::mutex                             mutex;
    Ends                                   ends{Ends::afterPolls};
    int                                    pollsRunning{3};
    bool                                   byItself{};
    std::string                            refuseStart;   // not empty: a start is refused with it
    bool                                   pollFails{};
    std::optional<target_op::ProfileStart> started;
    target_op::ProfileStart                lastStart{};
    int                                    starts{};
    int                                    polls{};   // of the profile begun last
    int                                    stops{};
    int                                    pollsBehind{};   // polls when no profile was there
    std::function<void()>                  onEnd;

    uc_log::printer::TargetPort::Result access(std::span<TargetOp const> ops) {
        namespace to = uc_log::printer::target_op;
        std::scoped_lock<std::mutex> const  lock{mutex};
        std::vector<std::vector<std::byte>> out;
        for(auto const& op : ops) {
            if(auto const* r = std::get_if<to::Read>(&op)) {
                out.emplace_back(r->size, std::byte{0});
            } else if(std::holds_alternative<to::WriteWord>(op)) {
                out.emplace_back(4, std::byte{0});
            } else if(auto const* start = std::get_if<to::ProfileStart>(&op)) {
                if(!refuseStart.empty()) { return std::unexpected{refuseStart}; }
                started   = *start;
                lastStart = *start;
                ++starts;
                polls = 0;
                stops = 0;
                out.emplace_back();
            } else if(std::holds_alternative<to::ProfilePoll>(op)) {
                if(pollFails) {
                    return std::unexpected{std::string{"timed out: is the target connected?"}};
                }
                out.push_back(profileBytes(poll()));
            } else if(std::holds_alternative<to::ProfileStop>(op)) {
                ++stops;
                out.emplace_back();
            } else {
                return std::unexpected{std::string{"not in this test"}};
            }
        }
        return out;
    }

    Profile poll() {
        if(!started) {
            ++pollsBehind;
            return Profile{};
        }
        ++polls;
        if(ends == Ends::withItsSession && polls > 1) {
            started.reset();
            return Profile{};
        }
        bool const over = ends == Ends::afterPolls  ? polls > pollsRunning
                        : ends == Ends::whenStopped ? stops != 0
                                                    : false;
        if(!over) { return Profile{.state = Profile::State::running, .byItself = byItself}; }
        if(onEnd) { onEnd(); }
        Profile done{.state    = Profile::State::ended,
                     .byItself = byItself,
                     .lasted   = started->duration,
                     .cores    = {}};
        for(std::uint8_t core = 0; core != 8; ++core) {
            if(started->cores == 0 ? core != 0 : (started->cores & (1U << core)) == 0) { continue; }
            ProfileCore sum{.core = core, .none = 1};
            sum.count(0x100001e9U + 0x10, 6);   // ResetISR, the Thumb bit with it
            sum.count(0x100001c6U, 2);          // onIsr()
            sum.count(0x30000000U, 1);          // no function
            sum.samples = sum.none + sum.counted();
            done.cores.push_back(std::move(sum));
        }
        started.reset();
        return done;
    }

    template<typename F>
    auto with(F&& f) {
        std::scoped_lock<std::mutex> const lock{mutex};
        return std::forward<F>(f)();
    }
};

void profileTests() {
    auto const dir = std::filesystem::temp_directory_path()
                   / ("uc_log_inspector_profile_" + std::to_string(::getpid()));
    std::filesystem::create_directories(dir);
    auto const mapPath = (dir / "fw.map").string();
    { std::ofstream{mapPath} << lldMap; }
    uc_log::printer::MapFacts mapFacts{mapPath};
    ProfileTransport          fake;
    // a probe round trip: the virtual time moves only while the threads wait
    uc_log::test::FakeTargetPort port{[&](std::span<TargetOp const> ops) {
        uc_log::printer::Clock::sleep_for(std::chrono::milliseconds{1});
        return fake.access(ops);
    }};
    using Ends       = ProfileTransport::Ends;
    auto const hooks = TargetInspector::Hooks{.target  = &port,
                                              .map     = [&] { return mapFacts.get()->map; },
                                              .changed = [] {},
                                              .note    = [](std::string_view) {}};
    auto const ms    = [](int n) { return std::chrono::milliseconds{n}; };
    {
        TargetInspector inspector{hooks};
        auto const      snap = [&] { return inspector.snapshot().profile; };
        CHECK(eventually([&] { return inspector.snapshot().symbolCount != 0; }), "the map read");

        // no session: not started, said
        port.updateLink([](auto& link) { link.isRunning = 0; });
        CHECK(inspector.startProfile({.cores = 0, .duration = ms(50)}).empty(), "a start is taken");
        CHECK(eventually([&] { return !snap().error.empty(); })
                && snap().error.contains("not started: no target session") && !snap().running
                && fake.with([&] { return fake.starts; }) == 0,
              "no session: the start is refused in the page, nothing reaches the transport");
        port.updateLink([](auto& link) { link.isRunning = 1; });

        // a transport that refuses: its words in the page
        fake.with([&] { fake.refuseStart = "a profile runs already"; });
        CHECK(inspector.startProfile({.cores = 0, .duration = ms(50)}).empty(), "taken again");
        CHECK(eventually([&] { return snap().error.contains("a profile runs already"); })
                && snap().error.starts_with("not started: ") && !snap().running && !snap().result
                && fake.with([&] { return fake.polls; }) == 0,
              "refused by the transport: said, nothing polled");
        fake.with([&] { fake.refuseStart.clear(); });

        // a profile read by read: polled until it ends, then ranked by the map
        CHECK(inspector.startProfile({.cores = 0, .duration = ms(50)}).empty(), "a profile starts");
        CHECK(eventually([&] { return snap().result.has_value(); }), "it ends");
        auto run = snap();
        CHECK(run.error.empty() && !run.running && !run.endedEarly
                && run.resultRequest.duration == ms(50)
                && uc_log::test::need(run.result, "the result").views.size() == 1 && fake.with([&] {
                       return fake.lastStart.cores == 0 && fake.lastStart.duration == ms(50)
                           && fake.polls == 4 && fake.stops == 0;
                   }),
              "the start as asked, polled until it ended: no stop needed");
        auto const& view = uc_log::test::need(run.result, "the result").views[0];
        CHECK(view.functions.size() == 3 && view.functions[0].name == "ResetISR"
                && view.functions[0].samples == 6
                && view.functions[1].name == "Kvasir::Nvic::DefaultIsrs::onIsr()"
                && view.functions[2].name.empty() && view.none == 1 && view.samples == 10,
              "ranked by the map's functions, the samples in none as a row of their own");
        uc_log::printer::Clock::sleep_for(ms(300));
        CHECK(fake.with([&] { return fake.pollsBehind; }) == 0,
              "an ended profile is not looked at again");

        // a rebuilt image: the last result ranked anew by the new map, from the counts it kept
        {
            std::string text{lldMap};
            text.replace(text.find("                 ResetISR\n"),
                         std::string_view{"                 ResetISR\n"}.size(),
                         "                 Reset_Handler\n");
            uc_log::printer::Clock::sleep_for(ms(20));
            std::ofstream{mapPath} << text;
            // a second after the rewrite's own time stamp (not the real clock's now): differs from the first map's
            std::filesystem::last_write_time(mapPath,
                                             std::filesystem::last_write_time(mapPath)
                                               + std::chrono::seconds{1});
        }
        CHECK(
          eventually([&] {
              auto const r = snap().result;
              return r && r->views[0].functions[0].name == "Reset_Handler";
          }) && uc_log::test::need(snap().result, "the result").views[0].functions[0].samples == 6,
          "a new map: the last result's functions by its names");
        { std::ofstream{mapPath} << lldMap; }
        std::filesystem::last_write_time(mapPath,
                                         std::filesystem::last_write_time(mapPath)
                                           + std::chrono::seconds{2});
        CHECK(eventually([&] { return snap().result->views[0].functions[0].name == "ResetISR"; }),
              "and back");

        // Cancel pressed as the profile ends by itself: no stop goes out, it is a profile of its whole time
        fake.with([&] {
            fake.pollsRunning = 1;
            fake.onEnd        = [&] { inspector.stopProfile(); };
        });
        CHECK(inspector.startProfile({.cores = 0, .duration = ms(50)}).empty()
                && eventually([&] { return snap().result.has_value(); }),
              "a profile whose end meets a Cancel");
        CHECK(!snap().endedEarly && fake.with([&] { return fake.stops; }) == 0,
              "ended by itself before the Cancel's stop: not cancelled");
        fake.with([&] {
            fake.pollsRunning = 3;
            fake.onEnd        = nullptr;
        });

        // one that runs until stopped, by the probe itself: a second start refused, Cancel ends it
        fake.with([&] {
            fake.ends     = Ends::whenStopped;
            fake.byItself = true;
        });
        auto const t0     = uc_log::printer::Clock::now();
        auto const starts = fake.with([&] { return fake.starts; });
        CHECK(inspector.startProfile({.cores = 3, .duration = std::chrono::seconds{10}}).empty()
                && eventually([&] { return snap().running && snap().byItself; }),
              "two cores for 10 s: running, by the probe itself");
        CHECK(!snap().result, "a new start drops the last result");
        CHECK(inspector.startProfile({.cores = 0, .duration = ms(50)}).contains("runs already")
                && fake.with([&] { return fake.starts; }) == starts + 1,
              "a second start while one runs: refused, the transport never sees it");
        inspector.stopProfile();
        CHECK(eventually([&] { return snap().result.has_value(); }), "Cancel: it ends");
        run = snap();
        CHECK(run.endedEarly && !run.running
                && uc_log::test::need(run.result, "the result").views.size() == 3
                && !uc_log::test::need(run.result, "the result").views[0].core
                && uc_log::test::need(run.result, "the result").views[0].samples == 20
                && fake.with([&] { return fake.stops; }) == 1
                && uc_log::printer::Clock::now() - t0 < std::chrono::seconds{1},
              "a ProfileStop, once; what was sampled is the result, all cores together first; long "
              "before its "
              "time");
        uc_log::printer::Clock::sleep_for(ms(300));
        CHECK(fake.with([&] { return fake.pollsBehind; }) == 0, "and nothing polled after it");

        // a target that stops answering: said, and the profile is not left running for nobody
        fake.with([&] { fake.pollFails = true; });
        CHECK(inspector.startProfile({.cores = 0, .duration = ms(50)}).empty()
                && eventually([&] { return !snap().error.empty(); }),
              "a poll that fails ends it");
        CHECK(snap().error == "timed out: is the target connected?" && !snap().running
                && !snap().result && fake.with([&] { return fake.stops; }) == 1,
              "its words in the page, a stop behind it");
        fake.with([&] { fake.pollFails = false; });

        // gone with its session (a reset)
        fake.with([&] { fake.ends = Ends::withItsSession; });
        CHECK(inspector.startProfile({.cores = 0, .duration = ms(50)}).empty() && eventually([&] {
                  return snap().error.contains("ended with the connection it ran on");
              }) && !snap().running,
              "a profile gone with its session: said");

        // one that never ends: stopped behind its time and the grace, given up the grace after
        fake.with([&] { fake.ends = Ends::never; });
        CHECK(inspector.startProfile({.cores = 0, .duration = ms(100)}).empty()
                && eventually([&] { return !snap().error.empty(); }, 800),
              "a profile that does not end");
        CHECK(snap().error == profileNotEnded && !snap().running
                && fake.with([&] { return fake.stops; }) == 1,
              "stopped once, then given up: said");

        inspector.clearProfile();
        CHECK(!snap().result && snap().error.empty(), "Clear: the last result and error go");

        // a profile left running when the inspector goes
        fake.with([&] { fake.ends = Ends::whenStopped; });
        CHECK(inspector.startProfile({.cores = 0, .duration = std::chrono::seconds{10}}).empty()
                && eventually([&] { return snap().running; }),
              "running as the inspector goes");
    }
    CHECK(fake.with([&] { return fake.stops; }) == 1,
          "the inspector's end stops it: nobody's otherwise");
    std::filesystem::remove_all(dir);
}

// The ring on the trace page: the constant `descriptor` found next to `storage` by name, the count re-read at the
// storage's start, the records wrapped around the capacity.
void ringDescriptorTests() {
    static constexpr char const* map
      = "     VMA      LMA     Size Align Out     In      Symbol\n"
        "10000000 10000000     1a18     4 .text\n"
        "100001e8 100001e8      424     4         x.lto.o:(.text.ResetISR)\n"
        "100001e9 100001e9      424     1                 ResetISR\n"
        "10002000 10002000      100     4 .rodata\n"
        "10002000 10002000        c     4                 Kvasir::Trace::Ring<X, 4u, "
        "Y>::descriptor\n"
        "1000a884 1000a884       10     1                 Kvasir::Trace::Ring<X, 4u, Y>::layout\n"
        "20000100 20000100      100     4 .bss\n"
        "2000010c 2000010c       24     4                 Kvasir::Trace::Ring<X, 4u, Y>::storage\n";
    auto const dir = std::filesystem::temp_directory_path()
                   / ("uc_log_inspector_ring_" + std::to_string(::getpid()));
    std::filesystem::create_directories(dir);
    auto const mapPath = (dir / "fw.map").string();
    { std::ofstream{mapPath} << map; }
    uc_log::printer::MapFacts mapFacts{mapPath};
    FakeTarget                target;
    // a probe round trip: the virtual time moves only while the threads wait
    uc_log::test::FakeTargetPort port{[&](std::span<TargetOp const> ops) {
        uc_log::printer::Clock::sleep_for(std::chrono::milliseconds{1});
        return target.access(ops);
    }};
    using namespace records;
    target.put(0x10002000U, words({traceMagic, (4U << 16) | 2U, 0x1000a884U}));
    target.put(0x1000a884U, std::as_bytes(std::span{"edges:us,level"}));
    // 6 records written, capacity 4: records 2..5 kept in slots 2,3,0,1; the word at +8 is 50, not the count
    target.put(0x2000010cU, words({6, 40, 1, 50, 0, 20, 1, 30, 0}));

    TargetInspector inspector{
      TargetInspector::Hooks{.target  = &port,
                             .map     = [&] { return mapFacts.get()->map; },
                             .changed = [] {},
                             .note    = [](std::string_view) {}}
    };
    CHECK(eventually([&] { return inspector.snapshot().rings.size() == 1; }),
          "ring found by its storage");
    inspector.setPage(TargetInspector::Page::trace);
    CHECK(eventually([&] {
              auto const s = inspector.snapshot();
              return !s.rings.empty() && (!s.rings[0].rows.empty() || !s.rings[0].error.empty());
          }),
          "ring read");
    auto const s = inspector.snapshot();
    CHECK(s.rings[0].error.empty(), "descriptor layout: a valid header");
    CHECK(s.rings[0].name == "edges" && s.rings[0].fields.size() == 2
            && s.rings[0].fields[1] == "level" && s.rings[0].count == 6 && s.rings[0].capacity == 4,
          "descriptor layout: name, fields, count, capacity");
    CHECK(s.rings[0].writtenWhileReading == 0, "count re-read at the storage's start");
    CHECK(s.rings[0].rows.size() == 4 && s.rings[0].rows[0].index == 2
            && s.rings[0].rows[0].values[0] == 20 && s.rings[0].rows[3].index == 5
            && s.rings[0].rows[3].values[0] == 50,
          "descriptor layout: rows oldest first");
    std::filesystem::remove_all(dir);
}

}   // namespace

int main(int    argc,
         char** argv) {
    // the inspector's polling on the virtual clock: no check depends on how fast the machine runs
    uc_log::printer::VirtualTime const virtualTime;
    return uc_log::test::run(argc,
                             argv,
                             {
                               {           "mapTests",            mapTests},
                               {        "recordTests",         recordTests},
                               {   "symbolMatchTests",    symbolMatchTests},
                               {     "inspectorTests",      inspectorTests},
                               {       "profileTests",        profileTests},
                               {"ringDescriptorTests", ringDescriptorTests},
    });
}
