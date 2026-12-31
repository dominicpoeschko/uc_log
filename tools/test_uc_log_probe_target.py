#!/usr/bin/env python3
"""uc_log_probe_target.py against a fake printer (a control socket that answers) and a fake uc_log_probe_tool (a
script that writes down its arguments): a printer that serves the target is asked and the tool is not run; without
one the tool runs with the target's arguments and its exit code is the script's; a printer's refusal is exit 1; a
reset takes any printer of the tree - and a printer is used only on the probe the target's argument file names
(uc_log_printer_probe.py: `where`, `compare`, and whose process answers a control socket). No clock is read: every wait
is for a socket or a process.
"""
import contextlib
import io
import json
import os
import socket
import stat
import sys
import tempfile
import threading
import unittest
import unittest.mock
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import uc_log_printer_probe as place  # noqa: E402
import uc_log_probe_target as target  # noqa: E402
from uc_log_client import control_socket_path  # noqa: E402


class FakePrinter:
    """A control socket in `log_dir` that answers every request line: a ping with a pong, `refuse` with an error,
    anything else with its own command, a status with the probe it is `connected` to (changes 0: the one its arguments name); `asked`
    holds the requests."""

    def __init__(self, log_dir: Path, refuse: str | None = None):
        self.connected: dict | None = {"changes": 0, "backend": "jlink", "by": "usb",
                                       "host": "", "probe": ""}
        self.serial = 0
        log_dir.mkdir(parents=True, exist_ok=True)
        self.log_dir = log_dir
        self.asked: list[dict] = []
        self.refuse = refuse
        self.server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.server.bind(str(control_socket_path(log_dir)))
        self.server.listen(8)
        self.thread = threading.Thread(target=self.serve, daemon=True)
        self.thread.start()

    def serve(self):
        while True:
            try:
                peer, _ = self.server.accept()
            except OSError:
                return
            with peer:
                pending = b""
                while True:
                    chunk = peer.recv(4096)
                    if not chunk:
                        break
                    pending += chunk
                    while b"\n" in pending:
                        raw, pending = pending.split(b"\n", 1)
                        req = json.loads(raw)
                        self.asked.append(req)
                        if req["cmd"] not in ("ping", "status") and self.refuse is not None:
                            answer = {"cmd": "error", "error": self.refuse}
                        else:
                            answer = {"cmd": req["cmd"]}
                            if req["cmd"] == "status" and self.connected is not None:
                                answer.update(
                                    connection=self.connected, probe_serial=self.serial)
                        peer.sendall((json.dumps(answer) + "\n").encode())

    def stop(self):
        self.server.shutdown(socket.SHUT_RDWR)  # wakes the accept
        self.server.close()
        self.thread.join()

    def requests(self) -> list[dict]:
        """What was asked of it, but for whether it is there and on which probe."""
        return [r for r in self.asked if r["cmd"] not in ("ping", "status")]


class Dispatch(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.log_root = self.dir / "rtt_log"
        self.log_dir = self.log_root / "blink_debug"
        self.log_dir.mkdir(parents=True)
        self.args_file = self.dir / "blink_debug.printer_args"
        self.args_file.write_text(
            "--device\nRP2350_M33_0\n--backend\nprobe\n--usb_probe\nany\n")
        self.ran = self.dir / "tool_ran.json"
        self.tool = self.dir / "fake_tool"
        self.exit_code = 0
        self.write_tool()
        self.printers: list[FakePrinter] = []
        # the fake printers are threads of this process: what their argv would be is said here - by default the
        # probe the argument file names; `self.argv[log directory]` puts one printer elsewhere
        self.argv: dict[Path, list[str]] = {}
        patch = unittest.mock.patch.object(
            target, "printer_argv", side_effect=self.printer_argv)
        patch.start()
        self.addCleanup(patch.stop)

    def printer_argv(self, control: Path):
        for number, p in enumerate(self.printers):
            if control_socket_path(p.log_dir) == control:
                argv = self.argv.get(
                    p.log_dir, ["--backend", "probe", "--usb_probe", "any"])
                return 4000 + number, ["uc_log_printer", *argv]
        return None

    def tearDown(self):
        for p in self.printers:
            p.stop()
        self.tmp.cleanup()

    def write_tool(self):
        self.tool.write_text(f"#!{sys.executable}\nimport json, sys\n"
                             f"open({str(self.ran)!r}, 'w').write(json.dumps(sys.argv[1:]))\n"
                             f"sys.exit({self.exit_code})\n")
        self.tool.chmod(self.tool.stat().st_mode | stat.S_IXUSR)

    def printer(self, log_dir: Path, refuse: str | None = None) -> FakePrinter:
        p = FakePrinter(log_dir, refuse)
        self.printers.append(p)
        return p

    def run_script(self, *argv: str, more: tuple[str, ...] = ()) -> int:
        return target.main([*argv, "--tool", str(self.tool), "--args-file", str(self.args_file), *more])

    def tool_args(self) -> list[str] | None:
        return json.loads(self.ran.read_text()) if self.ran.exists() else None

    def test_flash_without_a_printer_runs_the_tool(self):
        self.assertEqual(self.run_script(
            "flash", "--log-dir", str(self.log_dir)), 0)
        self.assertEqual(self.tool_args(), [
                         "flash", "--args_file", str(self.args_file)])

    def test_the_tools_exit_code_is_the_scripts(self):
        for code in (1, 3):
            self.exit_code = code
            self.write_tool()
            self.assertEqual(self.run_script(
                "flash", "--log-dir", str(self.log_dir)), code)

    def test_no_tool_there_is_no_probe(self):
        self.tool.unlink()
        self.assertEqual(self.run_script(
            "flash", "--log-dir", str(self.log_dir)), 3)

    def test_flash_goes_through_the_printer_that_serves_the_target(self):
        printer = self.printer(self.log_dir)
        self.assertEqual(self.run_script(
            "flash", "--log-dir", str(self.log_dir)), 0)
        self.assertEqual(printer.requests(), [{"cmd": "flash", "changes": 0}])
        self.assertIsNone(self.tool_args(),
                          "the tool is not run beside a printer")

    def test_another_targets_printer_does_not_flash_this_one(self):
        other = self.printer(self.log_root / "other_debug")
        self.assertEqual(self.run_script(
            "flash", "--log-dir", str(self.log_dir)), 0)
        self.assertEqual(other.requests(), [])
        self.assertEqual(self.tool_args(), [
                         "flash", "--args_file", str(self.args_file)])

    def test_a_printers_refusal_is_exit_1(self):
        printer = self.printer(
            self.log_dir, refuse="flash failed: the flash does not hold what was programmed")
        self.assertEqual(self.run_script(
            "flash", "--log-dir", str(self.log_dir)), 1)
        self.assertEqual(printer.requests(), [{"cmd": "flash", "changes": 0}])
        self.assertIsNone(self.tool_args(),
                          "and the tool does not try behind it")

    def test_a_dead_printers_socket_file_is_no_printer(self):
        dead = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        dead.bind(str(control_socket_path(self.log_dir)))
        dead.close()  # the file stays, nobody accepts
        self.assertEqual(self.run_script(
            "flash", "--log-dir", str(self.log_dir)), 0)
        self.assertEqual(self.tool_args(), [
                         "flash", "--args_file", str(self.args_file)])

    def test_reset_without_a_printer_runs_the_tool(self):
        self.assertEqual(self.run_script(
            "reset", "--log-root", str(self.log_root)), 0)
        self.assertEqual(self.tool_args(), [
                         "reset", "--args_file", str(self.args_file)])
        self.assertEqual(self.run_script("reset", "--line",
                         "--log-root", str(self.log_root)), 0)
        self.assertEqual(self.tool_args(), [
                         "reset", "--args_file", str(self.args_file), "--line"])

    def test_reset_takes_any_printer_of_the_tree(self):
        printer = self.printer(self.log_root / "other_debug")
        self.assertEqual(self.run_script(
            "reset", "--log-root", str(self.log_root)), 0)
        self.assertEqual(printer.requests(), [{"cmd": "reset", "changes": 0}])
        self.assertEqual(self.run_script("reset", "--line",
                         "--log-root", str(self.log_root)), 0)
        self.assertEqual(printer.requests()
                         [-1], {"cmd": "reset", "line": True, "changes": 0})
        self.assertIsNone(self.tool_args())

    def test_reset_without_a_log_root_runs_the_tool(self):
        self.assertEqual(self.run_script(
            "reset", "--log-root", str(self.dir / "none")), 0)
        self.assertEqual(self.tool_args(), [
                         "reset", "--args_file", str(self.args_file)])

    def test_a_printer_on_another_probe_does_not_flash(self):
        """The tree was pointed at another probe while the target's printer stayed on the old one: through it the
        image would go to the old probe's board - and the tool beside it would leave a printer decoding another
        board's log. Neither: exit 1 and the printer named."""
        printer = self.printer(self.log_dir)
        for theirs, text in ((["--probe", "Some J-Link"], "sits on J-Link 'Some J-Link'"),
                             (["--host", "192.0.2.7", "--backend", "probe"],
                              "sits on the Kvasir probe at 192.0.2.7"),
                             ([], "sits on whichever J-Link is on USB")):
            self.argv[self.log_dir] = theirs
            with contextlib.redirect_stderr(io.StringIO()) as err:
                self.assertEqual(self.run_script(
                    "flash", "--log-dir", str(self.log_dir)), 1, theirs)
            self.assertIn(f"not flashed: the printer of {self.log_dir} (pid 4000) {text}, blink_debug.printer_args "
                          "names the Kvasir probe on USB", err.getvalue())
            self.assertEqual(printer.requests(), [],
                             "the printer is not asked to")
            self.assertIsNone(self.tool_args(),
                              "and the tool does not flash beside it")

    def test_a_printer_connected_elsewhere_in_its_window(self):
        """Its arguments stay what they were: what it answers counts, both ways."""
        printer = self.printer(self.log_dir)
        printer.connected = {"backend": "jlink", "by": "usb",
                             "host": "", "probe": "Some J-Link", "changes": 1}
        with contextlib.redirect_stderr(io.StringIO()) as err:
            self.assertEqual(self.run_script(
                "flash", "--log-dir", str(self.log_dir)), 1)
        self.assertIn(
            "(pid 4000) was connected to J-Link 'Some J-Link' in its window, ", err.getvalue())
        self.assertEqual(printer.requests(), [])
        self.argv[self.log_dir] = ["--probe", "Some J-Link"]
        self.args_file.write_text(
            "--device\nRP2350_M33_0\n--host\n192.0.2.7\n--backend\nprobe\n")
        printer.connected = {"backend": "probe", "by": "address",
                             "host": "192.0.2.7", "probe": "", "changes": 2}
        self.assertEqual(self.run_script(
            "flash", "--log-dir", str(self.log_dir)), 0)
        self.assertEqual(printer.requests(), [{"cmd": "flash", "changes": 2}])
        # a name for the address: maybe this probe, maybe another - no yes for a printer that was connected elsewhere
        printer.connected.update(by="search", probe="bench", changes=3)
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(self.run_script(
                "flash", "--log-dir", str(self.log_dir)), 1)
        self.assertEqual(len(printer.requests()), 1)

    def test_a_printer_that_does_not_say_where_it_is(self):
        printer = self.printer(self.log_dir)
        printer.connected = None
        with contextlib.redirect_stderr(io.StringIO()) as err:
            self.assertEqual(self.run_script(
                "flash", "--log-dir", str(self.log_dir)), 1)
        self.assertIn("does not say which probe it is on", err.getvalue())
        self.assertEqual(printer.requests(), [])
        self.assertIsNone(self.tool_args(),
                          "and the tool does not flash beside it")

    def test_a_printer_whose_probe_the_arguments_do_not_tell_is_used(self):
        """`usb` (whichever probe is on USB) and a serial number may be one probe: as before, the printer flashes."""
        printer = self.printer(self.log_dir)
        self.argv[self.log_dir] = ["--backend",
                                   "probe", "--usb_probe", "0BADF00D"]
        self.assertEqual(self.run_script(
            "flash", "--log-dir", str(self.log_dir)), 0)
        self.assertEqual(printer.requests(), [{"cmd": "flash", "changes": 0}])

    def test_a_printer_that_cannot_be_read_is_used(self):
        printer = self.printer(self.log_dir)
        with unittest.mock.patch.object(target, "printer_argv", return_value=None):
            self.assertEqual(self.run_script(
                "flash", "--log-dir", str(self.log_dir)), 0)
        self.assertEqual(printer.requests(), [{"cmd": "flash", "changes": 0}])

    def test_reset_passes_over_a_printer_on_another_probe(self):
        """A tree with images for two boards: the printer of the other board's image is not this reset's."""
        jlink = self.printer(self.log_root / "a_wired_debug")
        self.argv[jlink.log_dir] = ["--probe", "Some J-Link"]
        with contextlib.redirect_stderr(io.StringIO()) as err:
            self.assertEqual(self.run_script(
                "reset", "--log-root", str(self.log_root)), 0)
        self.assertEqual(jlink.requests(), [])
        self.assertEqual(self.tool_args(), [
                         "reset", "--args_file", str(self.args_file)])
        self.assertIn(f"the printer of {jlink.log_dir} (pid 4000) sits on J-Link 'Some J-Link', not on the Kvasir probe on USB: "
                      "not asked", err.getvalue())
        self.ran.unlink()
        mine = self.printer(self.log_root / "other_debug")
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(self.run_script(
                "reset", "--log-root", str(self.log_root)), 0)
        self.assertEqual((jlink.requests(), mine.requests()),
                         ([], [{"cmd": "reset", "changes": 0}]))
        self.assertIsNone(self.tool_args())

    def test_an_argument_file_that_is_not_there(self):
        self.args_file.unlink()
        with contextlib.redirect_stderr(io.StringIO()) as err:
            self.assertEqual(self.run_script(
                "flash", "--log-dir", str(self.log_dir)), 2)
        self.assertIn(
            "blink_debug.printer_args: No such file or directory", err.getvalue())

    def test_more_options_go_to_the_tool(self):
        more = ("--", "--usb_probe", "00C0FFEE")
        self.assertEqual(self.run_script("flash", "--log-dir",
                         str(self.log_dir), more=more), 0)
        self.assertEqual(self.tool_args(), [
                         "flash", "--args_file", str(self.args_file), "--usb_probe", "00C0FFEE"])

    def test_a_long_log_directory_has_its_socket_elsewhere(self):
        deep = self.log_root / ("x" * 120)
        self.assertNotEqual(control_socket_path(deep).parent, deep)
        control_socket_path(deep).parent.mkdir(mode=0o700, exist_ok=True)
        printer = self.printer(deep)
        try:
            self.assertEqual(self.run_script(
                "flash", "--log-dir", str(deep)), 0)
            self.assertEqual(printer.requests(), [
                             {"cmd": "flash", "changes": 0}])
        finally:
            printer.stop()
            self.printers.remove(printer)
            os.unlink(control_socket_path(deep))


class PrinterProbe(unittest.TestCase):
    """uc_log_printer_probe: which probe an argument list names, two of them compared, and whose process answers a
    control socket."""

    def test_the_probe_a_printer_answers(self):
        for now, found in ((("jlink", "usb", "", ""), place.Where("jlink", "", "", "")),
                           (("jlink", "usb", "", "Some"),
                            place.Where("jlink", "", "", "Some")),
                           (("jlink", "address", "192.0.2.7", ""),
                            place.Where("jlink", "", "192.0.2.7", "")),
                           (("probe", "usb", "", ""), place.Where(
                               "probe", "any", "", "")),
                           (("probe", "usb", "", "0BADF00D"),
                            place.Where("probe", "0BADF00D", "", "")),
                           # an address kept from before is not where it is
                           (("probe", "search", "192.0.2.7", "bench"),
                            place.Where("probe", "", "", "bench")),
                           (("probe", "address", "192.0.2.7", ""), place.Where("probe", "", "192.0.2.7", ""))):
            with self.subTest(now):
                self.assertEqual(place.where_now(
                    {"connection": {**dict(zip(("backend", "by", "host", "probe"), now)), "changes": 3},
                     "probe_serial": 7}), place.Now(found, 3, 7))
        with self.assertRaises(KeyError):
            place.where_now({"cmd": "status"})

    def test_two_serial_numbers_are_two_probes(self):
        def search(name):
            return place.Where("probe", "", "", name)
        self.assertEqual(place.compare(
            search("0BADF00D"), search("0badf00d")), place.SAME)
        self.assertEqual(place.compare(
            search("0BADF00D"), search("0BADF11D")), place.OTHER)
        self.assertEqual(place.compare(
            search("0BADF00D"), search("bench")), place.UNKNOWN)

    USB = ["--backend", "probe", "--usb_probe", "any"]

    def test_where_reads_both_spellings_and_the_last_one(self):
        self.assertEqual(place.where(["p", "--device", "D", "--probe", "Probe One", "--log_dir", "/d"]),
                         place.Where("jlink", "", "", "Probe One"))
        self.assertEqual(place.where(["p", "--host=192.0.2.7", "--backend=probe"]),
                         place.Where("probe", "", "192.0.2.7", ""))
        self.assertEqual(place.where(
            ["p", "--probe", "a", "--probe", "b"]).probe, "b")
        # --usb_probe means nothing to a J-Link printer; a flag at the very end has no value
        self.assertEqual(place.where(
            ["p", "--usb_probe", "any", "--probe"]), place.Where("jlink", "", "", ""))

    def test_a_printer_args_file(self):
        with tempfile.TemporaryDirectory() as d:
            file = Path(d, "t.printer_args")
            file.write_text(
                "--device\nD\n--probe\nProbe One\n--log_filter\n\n--backend\nprobe\n")
            self.assertEqual(place.where_of_file(
                file), place.Where("probe", "", "", "Probe One"))

    def test_compare(self):
        def w(*words):
            return place.where(["p", *words])
        usb, serial = w(*self.USB), w("--backend",
                                      "probe", "--usb_probe", "0BADF00D")
        at, search = w("--host", "192.0.2.7", "--backend",
                       "probe"), w("--backend", "probe")
        named = w("--probe", "bench", "--backend", "probe")
        jlink, any_jlink, net_jlink = w(
            "--probe", "Some J-Link"), w(), w("--host", "192.0.2.30")
        for a, b, want in (
                # a Kvasir probe is no J-Link
                (usb, jlink, place.OTHER), (at, net_jlink,
                                            place.OTHER), (search, any_jlink, place.OTHER),
                # J-Links: an address, a name, or whichever is there
                (jlink, jlink, place.SAME), (jlink, w(
                    "--probe", "Another"), place.OTHER),
                (jlink, any_jlink, place.UNKNOWN), (any_jlink,
                                                    any_jlink, place.UNKNOWN),
                (net_jlink, net_jlink, place.SAME), (net_jlink,
                                                     w("--host", "192.0.2.31"), place.OTHER),
                (net_jlink, jlink, place.OTHER), (net_jlink, any_jlink, place.OTHER),
                # a Kvasir probe on USB
                (serial, w("--backend", "probe", "--usb_probe", "0badf00d"), place.SAME),
                (serial, w("--backend", "probe", "--usb_probe", "12345678"), place.OTHER),
                (usb, serial, place.UNKNOWN), (usb, usb, place.UNKNOWN),
                # USB and the network are two ways, to one probe or to two
                (usb, at, place.OTHER), (serial, search,
                                         place.OTHER), (usb, named, place.OTHER),
                # on the network: an address with or without its port, a search by a name or for the only one
                (at, at, place.SAME), (at, w("--host",
                                             "192.0.2.8", "--backend", "probe"), place.OTHER),
                (at, w("--host", "192.0.2.7:4000", "--backend", "probe"), place.UNKNOWN),
                (w("--host", "192.0.2.7:4000", "--backend", "probe"),
                 w("--host", "192.0.2.7:4001", "--backend", "probe"), place.OTHER),
                (w("--host", "[2001:db8::7]:4000", "--backend", "probe"),
                 w("--host", "[2001:DB8::7]:4000", "--backend", "probe"), place.SAME),
                (w("--host", "2001:db8::7", "--backend", "probe"),
                 w("--host", "[2001:db8::7]:4000", "--backend", "probe"), place.UNKNOWN),
                (at, search, place.UNKNOWN), (at, named, place.UNKNOWN),
                (search, search, place.SAME), (named, named,
                                               place.SAME), (named, search, place.UNKNOWN),
                (named, w("--probe", "other", "--backend", "probe"), place.UNKNOWN)):
            self.assertEqual(place.compare(a, b), want, (a, b))
            self.assertEqual(place.compare(b, a), want, (b, a))

    def test_the_text_and_who_has_a_probe_to_itself(self):
        for words, text, exclusive in (
                (self.USB, "the Kvasir probe on USB", True),
                (["--backend", "probe", "--usb_probe", "0BADF00D"],
                 "Kvasir probe 0BADF00D on USB", True),
                (["--host", "192.0.2.7", "--backend", "probe"],
                 "the Kvasir probe at 192.0.2.7", False),
                (["--probe", "bench", "--backend", "probe"],
                 "Kvasir probe 'bench' (a search finds it)", False),
                (["--backend", "probe"], "the Kvasir probe a search finds", False),
                (["--host", "192.0.2.30"], "the J-Link at 192.0.2.30", True),
                (["--probe", "Some J-Link"], "J-Link 'Some J-Link'", True),
                ([], "whichever J-Link is on USB", True)):
            found = place.where(["p", *words])
            self.assertEqual((found.text, found.exclusive),
                             (text, exclusive), words)

    def test_the_process_behind_a_control_socket(self):
        """The kernel says who accepted (SO_PEERCRED): here this test, whose thread the fake printer is."""
        with tempfile.TemporaryDirectory() as d:
            printer = FakePrinter(Path(d, "log"))
            try:
                found = place.printer_argv(control_socket_path(Path(d, "log")))
            finally:
                printer.stop()
            self.assertIsNotNone(found)
            pid, argv = found
            self.assertEqual(pid, os.getpid())
            self.assertEqual(argv, [os.fsdecode(a) for a in
                                    Path(f"/proc/{os.getpid()}/cmdline").read_bytes().split(b"\0")[:-1]])
            self.assertIsNone(place.printer_argv(Path(d, "nobody.sock")))
            dead = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            dead.bind(str(Path(d, "dead.sock")))
            dead.close()
            self.assertIsNone(place.printer_argv(
                Path(d, "dead.sock")), "a file nobody accepts on")


if __name__ == "__main__":
    unittest.main()
