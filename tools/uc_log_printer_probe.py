"""Which probe a printer sits on: as an argument list says it (a `<target>.printer_args`, a running printer's argv) and
as the printer itself says it now, two of them compared, and the argv of the printer behind a control socket.

For the tools that go through "the printer that serves the target" (uc_log_probe_target.py, the SDK's kvasir_bench):
that printer is found by its log directory, and it may sit on another probe than the one the caller was told - the
tree was pointed at another probe after the printer started, or a person connected the printer to another one in its
window (its argv stays what it was: ask it, `where_now`). A flash through it then lands on the board of the OLD
probe and reports success.

Arguments compare as text: one probe has several names (a J-Link's nickname and serial number, a Kvasir probe on USB
and at its address), so `compare` answers "same", "other" or "unknown" and its callers decide what unknown means to
them - the one that flashes goes on, the one that would stop a printer does not.
"""
import os
import socket
import string
import struct
import typing
from pathlib import Path

from uc_log_client import connect

SAME, OTHER, UNKNOWN = "same", "other", "unknown"


class Where(typing.NamedTuple):
    """The probe an argument list names."""
    backend: str    # "probe": a Kvasir debug probe (--backend probe); "jlink": a J-Link
    # a Kvasir probe on USB (--usb_probe): "any" or its serial number; "" otherwise
    usb_probe: str
    # --host: the address of a network J-Link, or address[:port] of a Kvasir probe
    host: str
    probe: str      # --probe: a J-Link's nickname or serial number; the name a Kvasir probe is searched by

    @property
    def text(self) -> str:
        """For a message."""
        if self.backend == "probe":
            if self.usb_probe:
                return "the Kvasir probe on USB" if self.usb_probe == "any" else f"Kvasir probe {self.usb_probe} on USB"
            if self.host:
                return f"the Kvasir probe at {self.host}"
            return f"Kvasir probe '{self.probe}' (a search finds it)" if self.probe else "the Kvasir probe a search finds"
        if self.host:
            return f"the J-Link at {self.host}"
        return f"J-Link '{self.probe}'" if self.probe else "whichever J-Link is on USB"

    @property
    def exclusive(self) -> bool:
        """Whether one program has this probe to itself: any J-Link, and a Kvasir probe on USB. A Kvasir probe on the
        network takes several clients."""
        return self.backend != "probe" or bool(self.usb_probe)


def where(words: typing.Sequence[str]) -> Where:
    """The probe an argument list names: `flag value` or `flag=value` (cxxopts takes both), the last one counts - a
    printer's argv, or the lines of a <target>.printer_args."""
    found = {"--backend": "", "--usb_probe": "", "--host": "", "--probe": ""}
    for i, word in enumerate(words):
        flag, eq, value = word.partition("=")
        if flag in found and eq:
            found[flag] = value
        elif word in found and i + 1 < len(words):
            found[word] = words[i + 1]
    on_probe = found["--backend"] == "probe"
    return Where("probe" if on_probe else "jlink", found["--usb_probe"] if on_probe else "", found["--host"],
                 found["--probe"])


def where_of_file(args_file: Path) -> Where:
    """The probe a <target>.printer_args names (one argument a line)."""
    return where(args_file.read_text().split("\n")[:-1])


class Now(typing.NamedTuple):
    """What a printer says of its probe (where_now)."""
    where: Where
    # how often it became another one since the printer started. 0: it is on the probe its arguments name. A flash or
    # a reset sent with this number is refused by a printer that was connected elsewhere since
    changes: int
    serial: int     # the serial number of the probe it had its last session with; 0: none yet


def where_now(status: dict) -> Now:
    """The probe a printer sits on now, from its status answer: a person connects it to another probe, of either kind,
    in its window. KeyError for an answer that does not say."""
    now = status["connection"]
    if now["backend"] == "probe" and now["by"] == "usb":
        place = Where("probe", now["probe"] or "any", "", "")
    else:
        place = Where(now["backend"], "", now["host"]
                      if now["by"] == "address" else "", now["probe"])
    return Now(place, now["changes"], status["probe_serial"])


def _serial(name: str) -> str:
    """The name of a Kvasir probe as its serial number, "" for another name."""
    return name.upper() if len(name) == 8 and all(c in string.hexdigits for c in name) else ""


def _host_and_port(text: str) -> tuple[str, str]:
    """`host`, `host:port`, an IPv6 address whole or in brackets with a port (the printer's --host)."""
    if text.startswith("["):
        host, _, rest = text[1:].partition("]")
        return host.lower(), rest.removeprefix(":")
    if text.count(":") == 1:
        host, _, port = text.partition(":")
        return host.lower(), port
    return text.lower(), ""


def compare(a: Where, b: Where) -> str:
    """Whether two argument lists name one probe: SAME, OTHER, or UNKNOWN - the text does not say (one of them takes
    whichever probe is there, or they name it in two ways). A Kvasir probe on USB and one at an address are OTHER:
    two ways to what may be one probe are two ways."""
    if a.backend != b.backend:
        return OTHER
    if a.backend == "jlink":
        if a.host or b.host:
            return SAME if a.host == b.host else OTHER
        if a.probe and b.probe:
            # a nickname and the serial number of one J-Link read as two: a caller that knows the J-Links on USB
            # puts both into one spelling first
            return SAME if a.probe == b.probe else OTHER
        return UNKNOWN
    if a.usb_probe or b.usb_probe:
        if not (a.usb_probe and b.usb_probe):
            return OTHER
        if "any" in (a.usb_probe, b.usb_probe):
            return UNKNOWN
        return SAME if a.usb_probe.upper() == b.usb_probe.upper() else OTHER
    if a.host and b.host:
        (host_a, port_a), (host_b, port_b) = _host_and_port(
            a.host), _host_and_port(b.host)
        if host_a != host_b or (port_a and port_b and port_a != port_b):
            return OTHER
        # one of them leaves the port to the default
        return SAME if port_a == port_b else UNKNOWN
    if a.host or b.host:
        return UNKNOWN      # an address and a search
    # two searches: by one name (or none: the only probe there is), or two serial numbers
    if a.probe == b.probe or (_serial(a.probe) and _serial(a.probe) == _serial(b.probe)):
        return SAME
    return OTHER if _serial(a.probe) and _serial(b.probe) else UNKNOWN


def printer_argv(control: Path, timeout: float = 2) -> tuple[int, list[str]] | None:
    """(pid, argv) of the process that serves the control socket - asked from the kernel (SO_PEERCRED), so it is
    the process that answers there and no guess from a process list. None when nobody accepts, or the process cannot
    be read (it is gone, or another user's)."""
    try:
        sock = connect(control, timeout)
    except OSError:
        return None
    try:
        pid, _, _ = struct.unpack("3i", sock.getsockopt(
            socket.SOL_SOCKET, socket.SO_PEERCRED, struct.calcsize("3i")))
    except OSError:
        return None
    finally:
        sock.close()
    try:
        raw = Path(f"/proc/{pid}/cmdline").read_bytes()
    except OSError:
        return None
    return pid, [os.fsdecode(a) for a in raw.split(b"\0")[:-1]]
