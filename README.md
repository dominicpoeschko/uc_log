# UC_LOG

A great way to log your [kvasir-io project](https://github.com/kvasir-io) with an [jLink](https://www.segger.com/downloads/jlink/).
Looking for an example? Check out the [RP2350 template](https://github.com/kvasir-io/rp2350_template)

## Installing / Getting started

A quick guide to get the `uc_log` example GUI up and running:

```shell
git clone --recursive git@github.com:dominicpoeschko/uc_log.git
```

```shell
cd uc_log
```

```shell
mkdir build
```

```shell
cmake .. -DUC_LOG_BUILD_TEST_GUI=ON
```

```shell
cmake --build .
```

```shell
./uc_log_gui_test
```

## Features
- Terminal application
- Terminal GUI
- Enable/Disable log levels (trace, debug, info, warn. error, crit)
- Channel Selection
- Log filtering
- Display information
    - System Time
    - Function Name
    - Target Time
    - Source Location
    - Log Channel
    - Log Level
- Debug tools
    - Reset Target
    - Reset Debugger
    - Flash Target
- Build function
- The window's tabs (key, then what it shows; `0` lists every key and command):
    - `1` Logs, `2` Build, `3` Filter, `4` Settings, `5` Debugger, `6` Metrics, `7` Messages, `8` Health
    - `9` Inspect: the target's trace rings and watched values
    - `P` Profile: where the cores spend their time. ✎ asks for the time (1 ms to 10 min, 10 s at first) and the
      cores (none: the core the printer is attached to; a Kvasir debug probe samples any core by itself, a J-Link
      only the attached one), ▶ Start samples the program counter (DWT_PCSR) through the same `ProfileStart` /
      `ProfilePoll` / `ProfileStop` the control socket's `sample` uses, ■ Cancel ends it early and keeps what it
      sampled. The result is ranked by the functions of `--map_file`, for each core and all of them together (←→),
      with each function's samples, share and the shares down to it, under `kvasir_bench.py profile`'s totals line
      (samples, rate, those without a PC, those no table had room to count, failed reads, those outside every
      function). Inline frames and source lines: `kvasir_bench.py profile`
    - `0` Help

## Compile-time log level floor

`UC_LOG_MIN_LEVEL` (a `uc_log::LogLevel` enumerator name: `trace`, `debug`, `info`, `warn`, `error`, `crit`;
default `trace`) removes every `UC_LOG_*` call site below that level at compile time. Such a call site produces no code and
no entry in the string catalog, so the format strings do not end up in the firmware. The arguments are
still type-checked, so an unloggable argument is an error regardless of the floor.

```shell
-DUC_LOG_MIN_LEVEL=warn   # keep warn, error, crit
```

The current floor is available as `uc_log::minLevel`. An unknown name is a compile error.

With the Kvasir SDK, pass `MIN_LOG_LEVEL <trace|debug|info|warn|error|crit>` to
`target_configure_kvasir` or `kvasir_executable_variants` instead of setting the define by hand.

## A line at another source position

`UC_LOG_AT(level, line, file, fmt, args...)` is `UC_LOG` with the position given: a wrapper macro passes its caller's
`__LINE__` and `__FILE_NAME__` (the Kvasir SDK's `KVASIR_DETAIL_CHECK_LOG` does), so the line names the caller, not the
wrapper. `UC_LOG(level, fmt, ...)` is `UC_LOG_AT(level, __LINE__, __FILE_NAME__, fmt, ...)`. Without the catalog
(`REMOTE_FMT_USE_CATALOG=false`, host builds) a line takes the same record frame as on the target: the backend's
hooks (`noteRecord`, `lossMark` / `lossSettle`, `Sink.hpp`) run, only the string goes inline.

## Scoped configuration

The floor and the backend can be set per namespace, class, function or block without touching the call sites
(`uc_log/LogEnv.hpp`, after intel/compile-time-init-build's `CIB_LOG_ENV`). Every `UC_LOG_*` call uses the
`uc_log_env_t` name lookup finds; these macros redeclare it for their scope:

```cpp
namespace kvasir::i2c { UC_LOG_SCOPE_MIN_LEVEL(warn); }      // this driver logs warn and up

struct Motor {
    UC_LOG_SCOPE_BACKEND(MotorTag);                           // ComBackend<MotorTag>, LogClock<MotorTag>
};

void f() {
    UC_LOG_ENV(uc_log::setting::Backend<MotorTag>,            // several settings: one UC_LOG_ENV
               uc_log::setting::MinLevel<uc_log::LogLevel::info>);
    UC_LOG_WITH_ENV(uc_log::setting::MinLevel<uc_log::LogLevel::error>) { UC_LOG_W("dropped"); }
}
```

- A scope can raise the floor above `UC_LOG_MIN_LEVEL`, never lower it. Within that limit the innermost setting wins,
  so a function can lower its namespace's floor again.
- The backend defaults to `uc_log::Tag::User`; another tag needs its own `ComBackend<Tag>` and `LogClock<Tag>`.
- One `UC_LOG_ENV` / `UC_LOG_SCOPE_*` per scope: a second one, even from another header reopening the namespace, is a
  conflicting redeclaration of `uc_log_env_t`. Not at global scope, which holds the default.
- The macros compile without `USE_UC_LOG` too.

### Modules and signatures

Every log line knows the function it was written in, at no cost on the wire: its catalog id is the id of its **call
site** (remote_fmt `REMOTE_FMT_SITE`, `catalog.hpp`) - 0x8000 plus the address of a one-byte tag, one per call site and
per instantiation of the function it is in, in a section `remote_fmt_sites.<n>`. The tag's symbol is mangled with both
the line's format string and the function, so after the link remote_fmt's `tools/extract_sites.py` writes each site's
string and the demangled signature of its function into `<target>_string_constants.json` (`"Sites": {"<id>":
"<signature>"}`; the catalog is written once, whole, after the link: a printer that starts while the tree links reads
the previous one, which belongs to the image still on the board), and the printer looks a line's function up by the id
it came with. The header is
`("file", line, level, {}, """""")` (`"module", ` before the `"""` for an explicit module). The compiler never reads
`__PRETTY_FUNCTION__` for this: in the constant evaluator that read is what makes compiles slow.

Plain strings (sub-format strings, enum names, units) keep the generator's constant ids (0x0000-0x7FFF): an address is
a literal load, a generated id an immediate. On the target the site section is `remote_fmt_sites 0 (INFO)` in
Kvasir_SDK's `linker/common.ld`, never in the image; a host executable gets remote_fmt's
`cmake/remote_fmt_sites_host.ld`. Without a catalog (`REMOTE_FMT_USE_CATALOG=false`) there are no tags and no
function names.

The printer derives the rest once per site (`printer/SignatureTable.hpp`, `detail/Signature.hpp`):

- the **module**: the scope's components lowercased and joined with `.`, without a leading `Kvasir`, `detail` /
  `Detail`, anonymous namespaces, template arguments and the function itself. `UC_LOG_SCOPE_MODULE("name");` overrides
  it (it travels in the header, `("file", line, level, {}, "usb", """""")`); names are 1-63 characters of
  `a-z 0-9 _ . : / -`.

  | function | module |
  |---|---|
  | `Kvasir::Engine::Detail::logUp(...)` | `engine` |
  | `Kvasir::I2C::Bus<...>::run()` | `i2c.bus` |
  | `Kvasir::USB::CDC::Mixin<...>::handleSetup(...)` | `usb.cdc.mixin` |
  | `MyApp::Regulator::step(...)` | `myapp.regulator` |
  | `main()`, an `extern "C"` handler | none |

- the **function name**: the enclosing class with abbreviated template arguments, `::`, the function -
  `Device<FakeBusFor<>, FakeClockT<>, Tca9548a, DefaultConfig, NoReset, NoGate>::finishVerify_`; a lambda is
  `function::lambda`. Both compilers give the arguments (`Regulator<int>`), the demangled name has no return type.
- the **signature** itself: Settings, "📜 Full Signatures" shows the selected line's whole signature in a panel under
  the log; a copied line (`y`) and a `.txt` export take it too. The `.rttlog` and the control socket carry the short name only.

The printer shows the module as `[i2c.bus]` (Settings, "Modules") and lists the modules seen as a tree in the Filter
tab: unchecking `i2c` hides it and everything under it (`excludedModules` in `filter.json`). It is the 9th, last column
of the `.rttlog`. `kvasir_bench.py log` / `wait-for` take `--module NAME` / `--not-module NAME` with the same prefix rule.

### The filter file: compiled-out modules

`LogFilter.hpp` reads `uc_log_filter.txt` with `#embed` at compile time; call sites below its floor expand to nothing -
no code, no catalog string, no tag:

```
# uc_log_filter.txt
* = info          # every line: the global floor
i2c = warn        # i2c and everything below it (i2c.bus, i2c.device ...)
usb.cdc = off     # not one line
```

Levels `trace debug info warn error crit off`; a module matches itself and its children, the longest rule wins and
replaces the scope's `UC_LOG_SCOPE_MIN_LEVEL`; nothing goes below `*` or `UC_LOG_MIN_LEVEL`. A bad file is a compile
error (`logFilterFileIsInvalid`). The file is found in the directories given with `--embed-dir=` (not `-I`); with
Kvasir_SDK, pass `LOG_FILTER <file>` to `target_configure_kvasir` / `kvasir_executable_variants`, or put a
`uc_log_filter.txt` next to the project's CMakeLists. Without a file nothing is filtered. A line's module for the
filter is its explicit module or the one the same scan derives from `__PRETTY_FUNCTION__` - read only when the file
has module rules. The printer gets the file too (`--log_filter`) and marks the rules in the Filter tab's module tree
(`compiled ≥ warn`, `⛔ compiled out`), so a module that sends nothing says why.

## What a backend provides (the sink protocol)

A `ComBackend<Tag>` is a type with static members; only `write(std::span<std::byte const>)` is required. Every hook
uc_log asks for - which part asks, whether it may take the record's `LogLevel` - is in the table at the top of
`uc_log/Sink.hpp` (`initTransfer` / `finalizeTransfer` around one record, `RecordGuard`, `noteRecord`, `lossMark` /
`lossSettle`, `enterPanicMode` / `drain`, `kLevelFloor`, the duplex channels, the Startup and ISR members);
`FanOutBackend.hpp` forwards each of them to its sinks. What the table does not say:

- A record reaches `write` in one piece as long as it fits remote_fmt's staging bytes (`REMOTE_FMT_STAGING_BYTES`,
  32 by default: a record is gathered on the stack first), so an RTT ring in skip mode drops such a record whole
  rather than its middle. A longer one is written in pieces; `LossPolicy::Counted` stages every piece and publishes
  the record at its end.
- A line carries its time as the clock's tick count; the clock's period is text in the cataloged header
  (`123456[1/48000000]s` once the printer has put the count in). `LogClock<Tag>::now()` returns a `time_point` or a
  `duration` with an integral `rep`.
- `kLevelFloor` (a `static constexpr LogLevel`): every level from the floor up takes the floor's instantiation of
  a level-templated hook - fewer copies of the record code, for a backend that treats those levels alike. Never on
  one that routes by level (`LevelSplitRouter`).
- `uc_log::AlwaysAttached` (`AlwaysAttached.hpp`) is the debugger-present functor of a board that always assumes a
  host: with `rtt::BufferMode::skip` an unattached board drops lines instead of stalling.

## Runtime calls

What an application or the Kvasir SDK calls while the image runs, all but `metric` from `uc_log/Runtime.hpp`. Each goes
to the tag's backend (the hooks in `Sink.hpp`); `panicMode` and `drain` are nothing without a backend that has the
hook, so they compile in every image, and `bootsThatLogged` does not compile without a backend that counts boots (the
RTT backend, or a fan-out whose primary is one):

| call | header | what it does |
|---|---|---|
| `uc_log::panicMode<Tag>()` | `Runtime.hpp` | from here to the reset a record that does not fit waits while the host keeps reading (`LossPolicy::Counted`); `Kvasir::Panic::beginFatal()` calls it |
| `uc_log::drain<Tag>()` | `Runtime.hpp` | waits until the host has read every ring, or has stopped reading for the stall time - before a reset no printer was told about |
| `uc_log::bootsThatLogged<Tag>()` | `Runtime.hpp` | this board's count of boots that logged (16 bits, wraps; kept across resets, undefined after a power-on), as the printer reads it |
| `uc_log::metric<"name", "unit", "scope">(x)`, `uc_log::metric<"name", "scope">(q)` | `metric.hpp` | an argument of a log line that the host also records as a time series; an mp-units quantity brings its own unit |

## Building without `USE_UC_LOG`

Without `USE_UC_LOG` every `UC_LOG_*` call site still names its arguments, behind a constant-false condition: nothing
is evaluated and no code is emitted, but a value or helper that exists only to be logged counts as used, so it raises no
unused warning. Two things follow for code that has only ever been built without logging:

- every argument must compile in that build too: a variable declared under `#ifdef USE_UC_LOG` is an error;
- a `UC_LOG_*` call is a statement, not an expression, as it always was with `USE_UC_LOG`.

## The RTT backend

An application declares its RTT log backend with `uc_log::RttLog` (`src/uc_log/RttLog.hpp`): the debugger-present
functor, then options in any order, each kind at most once, the missing ones defaulted:

```cpp
template<> struct uc_log::ComBackend<uc_log::Tag::User>
  : uc_log::RttLog<Kvasir::Chip::DebuggerPresent, uc_log::Rings<1024, 256>,
                   uc_log::LossPolicy::Counted<Kvasir::Register::CpuHzCeiling<Kvasir::Tag::User>::value>> {};
```

- sizes (required): `Rings<Main, Isr = Main>` (per group a thread ring and one ring per ISR ring) or
  `ChannelSizes<...>` (every ring);
- `RingLayout<TwoCores<CoreId>, Router>`: a group of rings per core and per logical channel of a level router
  (`ChannelRouter.hpp`); default one core (`SingleCore`), one channel. `SingleCore` / `TwoCores<CoreId>`
  (`CortexM.hpp`) are the one answer to "which context, which core" - the ring choice and `FanOutBackendWith`
  (`FanOutBackendMulticore<CoreId, ...>` = `TwoCores<CoreId>`) both ask them;
- `Mode<rtt::BufferMode::...>`: default `skip`, a full ring drops the record (and `LossPolicy::Counted` announces it);
- `DuplexChannels<...>`, an ISR policy (below), a loss policy (`LossPolicy.hpp`, default `Silent`).
  `LossPolicy::Counted<CpuHzCeiling, PanicStallUs = 250'000>` takes the fastest CPU clock of the image in Hz, with no
  default (uc_log knows no chip; a panic's wait is counted in polls at it where the chip has no microsecond
  counter): a Kvasir image passes its chip's `Kvasir::Register::CpuHzCeiling<Kvasir::Tag::User>::value` (the chip's
  `WaitBounds.hpp`, included before the backend), another firmware the clock of its part.

It names one `RttComBackend<...>` (`src/uc_log/RttComBackend.hpp`); every layout's ring choice is host-tested
(`tests/rtt_ring_choice_tests.cpp`). A sink of your own (a USB queue, a black box) follows the protocol in
`src/uc_log/Sink.hpp`; `FanOutBackend.hpp` feeds several sinks at once, and `CortexM.hpp` has the IPSR context and the
PRIMASK record guard a sink can reuse.

## ISR log rings

The RTT backend takes an ISR policy as an option. It decides how the records of interrupts at different priority levels are kept apart
(`src/uc_log/IsrPolicy.hpp`):

- `IsrPolicy::SingleLevel<SilentLevels<...>>`, the default: one ISR ring, and every interrupt that may log runs at one
  level.
- `IsrPolicy::PerLevel<ActivePriority, Levels<...>, SilentLevels<...>>`: one ISR ring per listed level.
- `IsrPolicy::MaskedRecord`: one ISR ring, and each record from an ISR is written with interrupts masked.

With the Kvasir SDK, Startup checks the policy against the priorities the init steps set and fails the build when they
do not fit, so an application whose logging interrupts use more than one level has to choose a policy.

## RTT throughput, ring sizes, and the two ways the printer reads RTT

A ring holds what the target logs while the printer is busy elsewhere: **its size divided by the log rate is the time
it bridges.** At 100 KB/s a KiB is ~10 ms; at 600 KB/s (about what one SWD probe carries) a KiB is ~1.7 ms. The
printer reads a whole ring in one pass when only one ring has bytes, and at most half of each when several have, so a
ring should bridge a few of its own passes: as a rule, at least 50 ms of the image's peak log rate (16 KiB for a
thread that logs 300 KB/s in bursts, 4 KiB for an interrupt that logs 80 KB/s). What does not fit is dropped whole and
announced ("⚠ N log records lost on this channel"; "!" instead of "⚠" in an image without the catalog, whose inline
strings are ASCII - `uc_log/detail/LostRecord.hpp` holds the text the printer and the stress checker read), never torn.

The sizes are options of the backend: `Rings<Main, Isr>` (per group the thread ring, then each ISR ring) or
`ChannelSizes<thread, isr..., thread, isr...>` (per core and logical channel, the thread ring then its ISR rings). They
cost RAM one to one.

Measured with a J-Link at 15 MHz SWD on an RP2350, one producer logging as fast as asked (records of ~42 bytes),
nothing else on the probe's USB bus; "lossless up to" is the highest rate of the sweep (5k, 10k, 12.5k, 15k, 20k ...
records/s, each rate repeated) without a dropped record; near the edge single runs lose a few records now and then
(host scheduling), so the default reader's ISR figure is the rate where most runs lose nothing:

| | 16 KiB thread ring: lossless up to / saturated | 4 KiB ISR ring: lossless up to / saturated |
|---|---|---|
| the printer's own RTT reader (default) | ~430 KB/s / ~590 KB/s | ~275 KB/s (at ~340 KB/s 0.1-1.9 % lost) / ~400-450 KB/s |
| the J-Link DLL's RTT (`--rtt_via_dll`) | ~540 KB/s / ~665 KB/s | ~580 KB/s / ~650 KB/s |

The raw probe reads ~710 KB/s. A small ring suffers most with the default reader (4 KiB bridge ~6 ms at that rate,
about one pass): give an interrupt that logs hard a bigger ring.

**The default reader** (the printer reads the rings through memory accesses itself) moves a ring's read offset only
past bytes the printer holds: a stop, a reset or a flash leaves every unread byte in the target for the next session,
and a reset nobody announced is fenced by the image's RTT epoch, so no line arrives twice. Its memory reads are
synchronous (read over SWD, then ship over USB), which costs ~10 % of throughput against the DLL.

**`--rtt_via_dll`** (keyword `RTT_VIA_DLL`; a Kvasir tree: `-DUC_LOG_RTT_VIA_DLL=ON`) reads RTT through the J-Link DLL's
own RTT, which polls from the probe: the probe's full throughput, for measurements of very high log rates. Its known
weaknesses: when a session ends (the printer stops, resets or flashes the target) the DLL drops what it had read from
the target and not yet handed over, without a message; and after a reset nobody announced it can read part of the old
ring a second time. Use it for throughput, not where every line counts.

## Reboots, the RTT epoch and boots nobody read

The backends keep three words first in `.noInitLowRam` (`uc_log_boot_words`): an RTT epoch that is odd while a boot
re-initialises the control block and even once it is the new boot's (`preMemoryInit` / `postMemoryInit` in Startup),
and a count of boots that logged at least one record, with its complement as a check word
(`uc_log::bootsThatLogged()`). The printer reads the epoch after each ring's read-offset write: a boot since the
session began drops what that pass read and the next session reads the new boot from its first byte. From the count it
says how many boots passed unread between two sessions ("N boot(s) passed unread"), and when its own download wrote
over the count ("the boot count starts again"). A download that leaves the count standing replaces the image all the
same: the boots before it are no loss of this log and are said once as a status line, not counted as unread.

A reset seen behind the boot it belongs to starts no new epoch. The wait for one ends when a ring's write offset moves
while the epoch stays, or when the core has run on the image's vector table for a second with an even epoch: the log
goes on in the boot it is in. A core that is halted or in lockup does not run; the wait resets it as before. A map
without the vector table's symbol (`_LINKER_vectors_start_`) leaves the write offsets as the only sign.

## Which image runs

The printer reads two signs: VTOR, which every start writes with the address of its own vector table, and the build id
in RAM. The firmware check, the check of a RAM image and the loss ledger all use them; a ledger that is not the running
image's is not counted. Between the link of a new build and its hex file the ledger is not read: the hex file is behind
the map then. One that stays older is taken as it is after a few looks.

A build that was seen to run stays in the printer's memory: its map facts, its strings, its image and its build id. When
the tree is built anew and nobody flashes, the board goes on with the build before, and so does the printer: within a
session nothing changes, and at the next session start - a reset, a lost probe - it finds the kept build's id on the
target and decodes with the kept files. It says that the target does NOT run the files of the tree, once per rebuild as
an error and at every later session start as a status line; `status` says `earlier`. Once the new build is flashed, by
the printer or by another tool, its files are used again: the wait for a boot's control block looks for its build id all
the time. A link that failed leaves a new map beside the old hex file: the target does run that hex file, `status` says
`match`, and the kept files go with it. Where the target cannot be read, `status` says `unchecked` with the kept build's
CRC. Only images with a build id are kept, only the last one, and nothing is written to the disk: a printer started
after the rebuild says `different` and does not decode.

## The cut at the end of a ring nobody read

With `LossPolicy::Silent` a record goes into the ring in pieces of up to 32 bytes, and each piece goes in whole or not
at all. A ring that filled up while no printer read it therefore ends in a cut record. The printer says that once per
channel as the target's cut, with its bytes, when it has read past the place. It takes for the cut what is broken within
256 bytes on either side of the full ring's end, up to the first whole record behind it; damage anywhere else stays an
error. `LossPolicy::Counted` publishes whole records only and cuts none.

## Chip settings the printer takes

`target_add_uc_log_rtt_jlink` writes the printer's arguments for the chip to `<build>/<target>.printer_args` (tools such as
`kvasir_bench.py` start the printer from it). The keywords and the options they become are one table,
`printer_option_table` in `cmake/RttJlink.cmake`; ctest `uc_log_test_printer_args` compares the file a fixture project
writes with `tests/printer_args/golden/`. Its `JLINK_IP` option takes an address as it is; a caller that keeps the
address in an environment variable expands it itself (`JLINK_IP $ENV{X}`). Besides probe, device and speed the chip
package can set:

| option | what |
|---|---|
| `--flash_ready_signature` | `<address>,<mask>,<value>[+...]`: register words that hold while the flash is mapped; the firmware check and control-socket reads in the flash window wait for them (an XIP read while a boot ROM drives the flash can hang it) |
| `--flash_window` | `<base>,<size>`: the address range those reads are gated in |
| `--park_signature`, `--stall_signature` | register words of a chip parked or stalled in its boot ROM, and the writes that undo a stall; the printer recovers such a chip by itself |
| `--pre_reset_command`, `--flash_uncached_offset` | J-Link commands before a reset; the uncached alias of the flash for the firmware check |
| `--jlink_script_file` | a J-Link script the DLL runs at every connect, the first and every reconnect (e.g. one whose `InitTarget()` opens a chip locked by a debug key); keyword `JLINK_SCRIPT_FILE` |
| `--backend` | `jlink` (default) or `probe`: a Kvasir debug probe at `--host`, on USB (`--usb_probe`), or found on the network, instead of a J-Link ("A Kvasir debug probe instead of a J-Link"); keyword `BACKEND` |
| `--usb_probe` | with `--backend probe`: the Kvasir debug probe on USB instead of at `--host` or found by a search - `any` or its serial number; keyword `USB_PROBE` |
| `--debug_key_file` | a file with the debug key of an RP2350 locked by one: 32 hexadecimal digits, the key's 128 bits as one number (bits 15:0 = OTP row `KEYn_0`); a Kvasir debug probe enters it at every attach, the file is read at every connection and its contents are never shown; keyword `DEBUG_KEY_FILE` (a Kvasir tree: `-DUC_LOG_DEBUG_KEY_FILE=<file>`) |
| `--rtt_via_dll`, `--stall_first_step` | RTT through the DLL ("RTT throughput, ring sizes"); a test switch that starts the stall recovery ladder at step 2 or 3; keywords `RTT_VIA_DLL`, `STALL_FIRST_STEP` |
| `--rtt_via_printer` | on a Kvasir debug probe: the printer reads the rings itself instead of the probe ("A Kvasir debug probe instead of a J-Link"); keyword `RTT_VIA_PRINTER` |
| `--leave_stuck` | a target that is stuck, silent or locked up is not reset by itself: not by the printer, which says once what it found and that it left it, and not by a Kvasir debug probe (which frees a stuck bus by a reset otherwise); what is asked for is made; keyword `LEAVE_STUCK` (a Kvasir tree: `-DUC_LOG_LEAVE_STUCK=ON`) |

### A Kvasir debug probe instead of a J-Link

`--backend probe --host <address>` (keywords `BACKEND probe`, `JLINK_IP <address>`; a Kvasir tree:
`-DKVASIR_DEBUG_PROBE=host:<address>`) reaches the target through a Kvasir debug probe over the network instead of a
J-Link and its DLL; `--backend probe --usb_probe any|<serial>` (keyword `USB_PROBE`; a Kvasir tree:
`-DKVASIR_DEBUG_PROBE=usb` or `usb:<serial>`) reaches it on USB - the one probe there is, or the one with that serial
number (eight hexadecimal digits, as the printer writes it: `--usb_probe 00C0FFEE`). With `--usb_probe` a `--host` and
a `--probe` beside it are a J-Link's, and the printer leaves them. With
neither `--host` nor `--usb_probe` the printer searches with [slook](https://github.com/dominicpoeschko/slook), the
multicast service discovery (UDP port 7331, group 239.255.13.37): it asks for the services `kvasir-probe.#`, and every
probe on the link answers with its name, ports, serial number, build and the hash of its `Wire.hpp`
(`src/uc_log/probe/Discovery.hpp`). `--probe <name or serial number>` (decimal, or 8 hex digits; keyword `JLINK_PROBE`; a
Kvasir tree: `-DKVASIR_DEBUG_PROBE=net:<name or serial number>`, `net` for the only one)
takes the one it names, after the search's second (two probes may share a name - a host name set in their settings -
and one probe's serial number may be another's name: a name that names two is refused); without it the only one that
answers. Beside `--host`, `--probe` is the J-Link's
too. A Kvasir tree with `KVASIR_DEBUG_PROBE` set reads neither `JLINK_IP` nor `JLINK_PROBE`: its `flash_<target>`, `reset`
and `connect` go through the probe too ("One thing through a probe: uc_log_probe_tool").

**The window changes from one probe to another while it runs, also between a J-Link and a Kvasir probe.** The debugger
page's Connection box (and its "Name ..." dialog) lists the probes of both kinds, whichever the printer is on: the
J-Links on USB and on the network, the Kvasir probes on USB and those a search finds, one of another protocol marked
so. Choose one - or "at an address" and which kind is there - and press Connect: the old session ends, its probe is
free, and the log goes on in the same window, the same files and on the same control socket. The lists are made when the
page is opened first and by "List the probes"; the Kvasir probes' again every few seconds while it is open, the
J-Links' not, since looking for them holds up the log of a J-Link. A kind this printer cannot use is listed with the
reason: the Kvasir probes for a chip that is no RP2350, the J-Links without SEGGER's library.

- The other probe may have another board: the firmware check runs at every session, and a flash or a reset is that
  board's from then on.
- What the target logs meanwhile waits in its rings; what does not fit there is lost as in any pause.
- What was asked for one board is not done on the next one's, also between two probes of one kind: a flash or a reset
  that is waited for ends with an error when a change is asked for, one nobody waits for is dropped and said, and until
  the change is made every request is refused with "the printer changes to another debug probe".
- `status` counts the changes (`connection`.`changes`, 0 = where the command line says). A `flash` or `reset` request
  that carries the number it saw (`"changes": 0`) is refused where somebody has connected the printer to another probe
  since; `kvasir_bench` and a firmware tree's `flash_<target>` send it, and refuse a printer that was connected
  elsewhere unless its probe is the target's for sure.
- It is this printer's choice only: the next one starts with what its command line (the firmware tree) names.

The box's first line names the probe of the last connection: its serial number, the way
to it, its firmware's build and SWCLK as it is now - the control socket's `status` has the same (`backend`,
`probe_serial`, `probe_way`, `probe_build`, `swclk_khz`; a J-Link has no build and no SWCLK there), and in
`connection` the probe the printer is told to connect to now, which the command line no longer says after a change
(`tools/uc_log_printer_probe.py`, `where_now`). A probe reached only
through a router is named by `--host`. The reader is the same one - the same firmware check, resets, recovery, control
socket and window - on another transport (`host/uc_log/probe/ProbeTransport.hpp`). The
target is an RP2350: a probe knows no other chip. A printer built on a machine without SEGGER's library has this way
only: it says so when it is started for a J-Link, and the build after the library's installation has both. What differs:

- RTT is read by the probe itself: it reads the target's rings where the wires are, with the printer's own algorithm
  (`src/uc_log/host_rtt/Rings.hpp`: every byte once, a boot fenced by the RTT epoch), and tells their bytes on a
  second connection, the stream (`host/uc_log/probe/ProbeRtt.hpp`). The printer asks for every byte, so a printer
  slower than the log holds the target's rings back as any reader does. `--rtt_via_printer` (keyword
  `RTT_VIA_PRINTER`; a Kvasir tree: `-DUC_LOG_RTT_VIA_PRINTER=ON`) reads them from the PC through the probe instead,
  one round trip an access - for comparing the two;
- the log survives the connection: the printer has a place in the probe's stream, acknowledges what its reader has,
  and comes back to that place with every new connection - the probe hands out again what was on its way. A cut
  network, and the new connection the printer makes for every session, lose nothing and bring nothing twice. A
  printer that stops on its own (it closes RTT first) leaves the target alone: in between the log waits in the
  target's rings. One whose connection goes with RTT open - a printer killed, a network cut - is read for while it
  is away: the probe goes on reading into its place (64 KiB), also across a boot of the target, and answers a reset
  the firmware announces as the printer would; once that is full the probe waits, the rest stays in the target's
  rings, and what does not fit there the firmware counts. A printer with a `--log_dir` keeps its place across its
  own restart (the place's token is in that directory), and loses nothing when it is killed (SIGKILL, a crash): what it
  received is in a journal there before the probe is told of it, and the next printer on that directory writes what was
  not in the log file yet, into its own one (`probe_place*`: the place, its journal of at most 16 MiB, a copy of the
  string catalog, a lock; one printer a directory keeps them). What is not covered: a probe that restarts, a PC that
  loses power, a journal that could not be written (said);
- several printers can read one target's log at once: the probe reads the rings once and tells every client; a second
  one joins where the log stands, so its first line may begin in the middle of a record. One that is away for a
  while (a session's end, a reset it announced) finds what the others had the probe read when it is back - unless
  it stays away for minutes, or what is kept for it leaves the probe no room to read for the others;
- the probe and the printer must be built from the same `src/uc_log/probe/Wire.hpp`: they compare a hash of it before
  the first message, and a printer that meets another says so and stops asking - update the probe's firmware or this
  program so that both are built from the same uc_log. The message names the probe as its update takes it and the
  command: `just update host:<address>` (`usb`, `usb:<serial>`) in the checkout of the probe's firmware, which builds
  the image from the uc_log beside it and installs it. A probe takes a new firmware over a protocol of its own
  (`src/uc_log/probe/Update.hpp`) whatever hash either side has. That protocol is outside the hash but not fixed: its
  bytes are aglio's encoding of its messages, and they change when the messages or aglio's encoding do - a probe
  whose firmware speaks another update protocol than the update tool gets its next image through its own debug port; a probe that restarts (a client's
  `Reboot`, a new firmware) tells every stream first (`ProbeRestart`), and its connections end;
- several printers and tools can be on one probe at once; a reset one of them makes shows to the others as a reset
  from outside, as it would with a second J-Link client;
- the probe says what it is to blame for itself: a log with holes because the target's ring filled while a client of
  the probe was behind (`RttHeld`), a restart of the probe with its cause - a panic or a fault of its own firmware with
  its place, its watchdog -, and what goes wrong in it (its stacks, its debug wires' driver).
  `uc_log_probe_tool status` shows all of it;
- a target whose bus stays stuck for a second the probe frees by a reset, and says so; with `--leave_stuck`, or the
  probe's own setting of that name (`probe_config`), it leaves it as it is and says that;
- the control socket's `wait` and `sample` are done by the probe: it looks at a waited value, and samples the program
  counter, between its own reads of the log, at the rate of its wire and not of round trips to the PC. One profile
  a probe at a time; a profile ends with the connection it was begun on (a reset the printer makes or sees);
- `flash` goes through the probe: the build's hex image laid onto the flash's sectors as the probe names them, each
  sector the image touches sent whole (what the image leaves of it is erased), the others never touched; then the
  target is reset and halted at its reset vector, and the printer's reset lets it run. A failed attempt ends the
  flashing on the probe and resets the target to run; the printer tries again, as with a J-Link. While one client of
  a probe flashes, the target is that client's alone: the other printers say so, wait (two minutes at most for all
  their requests together, or until they are stopped) and begin a new session when it is done; a profile running
  then ends. An image that reaches beyond the probe's flash fails at its first sector there. A RAM image
  (`--ram_image`) is written with the probe's memory and register requests, and is not started when another client
  flashed the target in between (the printer loads it again);
- a chip locked by a debug key (RP2350, datasheet 3.5.9.2) is opened by the probe itself: `--debug_key_file` names
  the key, the probe enters it at every attach before it reads the cores' memory and keeps the last key that opened the
  chip for every attach after that (a client without a key of its own too); a chip that stays locked - no key given
  nor held, or not its key - ends the connection with "the chip's debug is locked";
- `--jlink_script_file` and `--rtt_via_dll` mean nothing to it.

On USB (`host/uc_log/probe/UsbChannel.hpp`, the device's side in `src/uc_log/probe/Usb.hpp`) the probe is one vendor
device with two interfaces, one a channel: control on endpoints 0x01 / 0x81, the stream on 0x02 / 0x82, so a stream
the printer reads slowly never holds up an answer. It is found by vendor and product id (2e8a:0009 - placeholders, no
product id is assigned to it yet) and the protocol byte of its interface 0 (0x4B); its serial number string is the
serial the printer shows for it. A session begins with SET_INTERFACE on both interfaces and the probe's open request,
and ends with its close, a pulled cable or a reset; while it lasts the printer tells the probe it is there (a request
every second), and a probe that hears nothing for 10 s ends it - a printer killed with the cable in leaves nothing
behind. The probe ends one by halting both interfaces (the printer's next transfer stalls: a lost connection, after
which it makes the next). Built only where pkg-config finds libusb-1.0, 1.0.27 or later (else a printer refuses
`--usb_probe` and says why, and reaches a probe by its address as before): `UsbLibusb.cpp` is the only file that sees
libusb; which device is a probe is `isProbe()` in `src/uc_log/probe/Usb.hpp`, which one a printer takes and what it
says otherwise `host/uc_log/probe/UsbFind.hpp`. On Linux the user needs access to the device, as for picotool: a udev
rule for 2e8a with `TAG+="uaccess"`. A probe on USB is one more client of the probe beside those on the network, up
to its four sessions; the printer's probe list shows the probes on USB.

#### One thing through a probe: uc_log_probe_tool

`uc_log_probe_tool` (`host/probe_tool.cpp`, its work in `host/uc_log/probe/ProbeTool.hpp`) is to a Kvasir debug probe
what JLinkExe with a command file is to a J-Link: one thing done, and the program ends. It needs no printer and no
build tree.

| command | does |
|---|---|
| `list` | the probes a search on the network finds - serial number, name, address, ports, sessions, build, "another protocol" - and the ones on USB; `--ask <address>[:<port>]` asks that address too (a probe beyond a router) |
| `status` | the probe alone: serial number, build, uptime, sessions, the target it has attached; why its run began (a restart asked for, a panic, a fault or a hang of its own firmware with its place, its watchdog, power), its loops' turns and its looks at the target's rings a second, its stacks, the faults of its debug wires |
| `attach` | attaches the target and says DPIDR, CPUID, SWCLK and whether the core runs; nothing on the target changes |
| `halt`, `go` | the core halted where it is - it stays so when the tool ends - and let run |
| `reset [--line \| --debug_reset \| --rescue]` | the target reset, it runs; `--line`: one pulse of its reset line ("no reset" where the line is not wired). `--debug_reset`: the whole chip over the two debug wires alone; `--rescue`: the same, and the chip stays in its boot ROM until it is flashed or reset - for an image that breaks the chip at every boot. A RAM image is loaded again and started |
| `flash` | `--hex_file` written as the printer writes it (reset with the pre-reset writes, the sectors, reset: the image runs), a RAM image loaded and started; a download that fails is tried again, three times in all |
| `verify` | `--hex_file` against the flash, by the target's SHA-256: exit 0 where a `flash` of it would write nothing, else 1 and how much differs. Nothing is written; the target starts again |
| `erase <address> <bytes>`, `erase --all` | a range of the flash, whole sectors, or all of it: erased and proven blank. Without a range and without `--all` it is refused |
| `dump <address> <bytes> <file>` | the target's memory into `<file>`, `.bin` or `.hex`. Flash as `flash` addresses it: read past the cache and past the address translation of an image that runs from a partition |
| `read <address> <bytes>`, `write <address> <word>...` | the target's memory |

The probe and the target are named as the printer takes them (`--usb_probe`, `--host`, `--probe`, none: the only one
a search finds; `--device`, `--speed`, `--debug_key_file`, `--pre_reset_command`, `--hex_file`, `--map_file`,
`--ram_image`), or all at once with `--args_file <target>.printer_args`: the tool takes the options it knows and
passes over a printer's others. A file without `--backend probe` is a J-Link target's - its `--host` and `--probe`
are not used, and the command line has to name the probe. `--json`: `list` and `status` as one JSON object. Exit
codes: 0 done, 1 not done (the probe was there), 2 the command line, 3 no probe (none found, not reached, held by
another program on USB, another protocol).

It is one more client of the probe: beside a printer over the network it works at once, and a printer sees its reset
as a reset from outside; on USB one program holds the probe, so with a printer on it the tool says that another
program has it open, and names `--host`: a probe that is on the network too is reached there beside the printer. That
is why a Kvasir tree's `flash_<target>` and `reset` run `tools/uc_log_probe_target.py` first: the printer that serves
the target's log directory does the flash or the reset itself when it answers (its log goes on), and the tool only
without one. In a firmware tree the tool is built beside the printer, in uc_log's host build
(`<tree>/kvasir_uc_log/uc_log_printer_host_build/uc_log_probe_tool`).

The fake probe of the host tests is `tests/support/FakeProbe.hpp`, its USB device in front of it
`tests/support/FakeUsbPort.hpp` (64-byte packets, short and zero-length packets, stalls, a device that is pulled, waits
on the printer's clock); a probe without a board, with a simulated target behind it, is `probe_sim` of the probe's
firmware repository.

## The printer's control socket

`uc_log_printer` serves one socket for tools: `control.sock` in the log directory (`build/rtt_log/<target>/`; too
long a path hashes into `/tmp/uc_log_<uid>/`), or `CONTROL_PORT` with `--transport tcp`. JSON lines, every object
tagged by `"cmd"`:

| kind | request (`cmd`) | answer |
|---|---|---|
| request/answer | `ping` | `{"cmd":"ping"}`: the printer is there |
| | `status` | running, halted, flashing, sessions, firmware check (match / different / earlier: the build before the tree's runs, decoded with its kept files / unchecked; build CRC), status errors, `log_seq` (the next log line's number), `started_us` |
| | `messages` | the newest n lines of the Messages tab (`time`, `level`, `text`; `kind` only where a message is not plain: `"halt"` for the core's halt, `"format_error"` for a log line the printer could not render - match the kind, the text is for people) |
| | `read` | target memory while the core runs, hex per piece, with the host time it came back |
| | `wait` | read a value until a condition holds or a timeout runs out; a probe that waits by itself (a Kvasir probe) looks at the value between its own reads, asked in slices of 10 ms, any other is asked read by read |
| | `sample` | the cores' sampled program counter (DWT_PCSR) for `duration_ms`, answered when it is over: for each core how often each address was met (`counts`, the most sampled first, at most `top` and never more than 80 000 over all cores of an answer: `addresses` and `counted` say what the list leaves out), all `samples`, those without an address (`none`: halted, asleep) and `failed` reads. A Kvasir probe samples by itself, any of the chip's cores (`cores`), while the log goes on; through a J-Link the printer reads it, 64 reads at a time between its log passes, on the core it is attached to - `cores` stays empty then, and the answer calls it core 0. DEMCR.TRCENA clear is an error |
| | `reset`, `flash` | done through the printer's own probe connection; the log session survives |
| | `halt`, `go` | the core halted / resumed through the probe's own calls, answered with `halted`; `write` refuses DHCSR (a halt written there behind the J-Link DLL's back hangs the DLL for good) |
| | `unit` | what the printer makes of a metric's unit text (`host/uc_log/printer/MetricUnit.hpp`): the unit its values are shown in (`display`, `scale`, `decimals`: `c℃` as `°C`, 0.01, 2) and its SI base units (`base`, `to_base`), equal for two units of one quantity (`mA s`, `A·s`); `known` false for a text it does not read |
| stream | `subscribe` (`log`, `messages`, `metrics`; module and level filters) | after the answer only `log` / `message` / `metric` events, and `dropped` (`lines`) where events were dropped for this client; a `metric` has `value` and `unit` as sent and the same value in the unit it is shown in (`display_value`, `display_unit`, `decimals`) |
| history | `subscribe` with `since_seq` or `last` (log stream) | the kept log lines from that seq on / the newest n through the filters, a `backlog_end` (`next_seq`, `lost`), then live lines - or, with `"follow":false`, the connection closes |

Every log line carries `seq`, counted from 0 at the printer's start. The printer keeps its log lines for the history,
oldest dropped past `--control_history_mb` (128 MiB); a `backlog_end` counts what was asked for but dropped. History
and live lines join without a gap or a repeat, and the history goes out as fast as the client reads it.

Clients do not hold each other up. A subscriber that stops reading has its own send queue (4 MiB), and the lines
past it are dropped for that subscriber only. The gap does not stay silent: once the queue has room again, the
client gets a `{"cmd":"dropped","lines":N}` event where the gap is, with N the exact number of events it missed.
The event comes ahead of the next line, or within a second when no line follows. `kvasir_bench wait-for` fails on
it with exit 5. `ping` and `subscribe` need no target, so the socket thread answers
them itself: they still answer when every worker waits in a probe call. A self-check notices when the socket thread
has not turned for 10 s, or when no worker has been free for that long. It writes one Status line saying so, with
each target request in flight and how long it has run, and writes another when it is over.

Failures answer `{"cmd":"error","error":"..."}`. The protocol is the glaze structs in
`host/uc_log/printer/ControlProtocol.hpp`. `doc/control_protocol/` holds what is generated from them - `schema.json`,
golden transcripts against a fake target, the stream of a fixed log, the socket path rule - and both ends are tested
against it: `uc_log_test_control_protocol` compares byte for byte, `tools/test_uc_log_client.py` checks the client
(`tools/uc_log_client.py`, used by Kvasir_SDK's `kvasir_bench.py`) and runs it against a real server. After a
deliberate change: `cmake --build <build> --target update_control_protocol`, update the client. The protocol has no
version: printer and client come from the same tree, and a line the other side does not know fails as malformed
input. The duplex channels keep their own sockets (`duplex.<n>.sock`).

## Contributing

"If you'd like to contribute, please fork the repository and use a feature
branch. Pull requests are warmly welcome."

## Links

- Repository: https://github.com/dominicpoeschko/uc_log
- Issue tracker: https://github.com/dominicpoeschko/uc_log/issues
- Related projects:
  - [kvasir-io](https://github.com/kvasir-io/Kvasir)
  - [rp2350_template](https://github.com/kvasir-io/rp2350_template)
  - [rtt](https://github.com/dominicpoeschko/rtt)
  - [remote_fmt](https://github.com/dominicpoeschko/remote_fmt)
  - [jlink connector](https://github.com/dominicpoeschko/jlink)
  - [cmake_helpers](https://github.com/dominicpoeschko/cmake_helpers)

## Licensing

"The code in this project is licensed under [MIT license](https://github.com/dominicpoeschko/uc_log/blob/master/LICENSE)."
