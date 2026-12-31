#!/usr/bin/env python3
"""uc_log_probe_target: flash or reset a firmware target whose board is on a Kvasir debug probe - through the printer
that serves the target when one answers (its log goes on, nothing is attached a second time), else with
uc_log_probe_tool. What a firmware tree's flash_<target> and reset targets run.

    uc_log_probe_target.py flash --log-dir <tree>/rtt_log/<target> --tool <uc_log_probe_tool>
                                 --args-file <tree>/<target>.printer_args
    uc_log_probe_target.py reset [--line] --log-root <tree>/rtt_log --tool <uc_log_probe_tool>
                                 --args-file <tree>/<target>.printer_args

flash: the printer of that log directory. reset: any printer of the tree (a directory under --log-root) that sits on
the probe the argument file names - a tree may hold images for a second board on another probe. More options for the
tool go behind `--`.

A printer is used only on the probe the argument file names (uc_log_printer_probe.py: what it answers, else its argv,
against the file). A tree pointed at another probe while the target's printer still runs on the old one, or a printer
connected to another one in its window: flash stops with exit 1 and says
which printer - through it the image would land on the old probe's board, with the tool beside it the printer would
decode another board's log with this image's strings. Where the arguments do not tell (one of them takes whichever
probe is there), the printer is used - unless it was connected to another probe since its start: then its probe has to be
the file's for sure. One that does not say where it is, is not used.

Exit codes: uc_log_probe_tool's (0 done, 1 not done, 2 the command line, 3 no probe); through a printer 0, or 1 with
the printer's reason.
"""
import argparse
import subprocess
import sys
from pathlib import Path

from uc_log_client import ControlError, alive, control_socket_path, req_flash, req_reset, req_status, request
from uc_log_printer_probe import OTHER, SAME, Where, compare, printer_argv, where, where_now, where_of_file

# how long a printer is given: a download with its retries, a reset with the boot behind it (kvasir_bench's)
FLASH_TIMEOUT = 150.0
RESET_TIMEOUT = 40.0
# and to say which probe it is on: one that is busy takes a moment, and without an answer nothing goes through it
STATUS_TIMEOUT = 10.0


def serving(log_dir: Path) -> Path | None:
    """The control socket of the printer that serves `log_dir`, when one answers there."""
    control = control_socket_path(log_dir)
    try:
        return control if alive(control) else None
    except ControlError:
        return None  # what answers there is no printer


class Refused(Exception):
    """A printer that is not used, and why."""


def usable(control: Path, mine: Where) -> int:
    """The number of the connection the printer behind `control` has now (its request names it, req_flash), when that is
    the probe `mine` as far as can be told; Refused: it sits on another one, or does not say."""
    found = printer_argv(control)
    who = f"pid {found[0]}" if found else "its process not known"
    try:
        now = where_now(request(control, req_status(), timeout=STATUS_TIMEOUT))
    except (ControlError, KeyError, OSError) as e:
        raise Refused(
            f"({who}) does not say which probe it is on ({type(e).__name__}: {e}); is it an older program, start it anew") from e
    if now.changes:
        if compare(mine, now.where) != SAME:
            raise Refused(
                f"({who}) was connected to {now.where.text} in its window")
    elif found is not None and compare(mine, where(found[1])) == OTHER:
        raise Refused(f"({who}) sits on {where(found[1]).text}")
    return now.changes


def printer_of_tree(log_root: Path, mine: Where) -> tuple[Path, Path, int] | None:
    """(log directory, control socket, its connection's number) of a printer that answers under `log_root` and sits on
    the probe `mine`: a printer of this tree on another probe has another board."""
    if not log_root.is_dir():
        return None
    for log_dir in sorted(p for p in log_root.iterdir() if p.is_dir()):
        control = serving(log_dir)
        if control is None:
            continue
        try:
            return log_dir, control, usable(control, mine)
        except Refused as why:
            print(
                f"the printer of {log_dir} {why}, not on {mine.text}: not asked", file=sys.stderr)
    return None


def through_printer(control: Path, req: dict, timeout: float, what: str, log_dir: Path) -> int:
    try:
        request(control, req, timeout=timeout)
    except (ControlError, OSError) as e:
        print(f"not {what} through the printer of {log_dir}: {e}",
              file=sys.stderr)
        return 1
    print(f"{what} through the printer of {log_dir}; its log goes on")
    return 0


def run_tool(tool: str, command: str, args_file: str, more: list[str]) -> int:
    try:
        return subprocess.run([tool, command, "--args_file", args_file, *more]).returncode
    except OSError as e:
        print(f"{tool}: {e}", file=sys.stderr)
        return 3


def main(argv: list[str]) -> int:
    more: list[str] = []
    if "--" in argv:
        at = argv.index("--")
        argv, more = argv[:at], argv[at + 1:]
    parser = argparse.ArgumentParser(prog="uc_log_probe_target.py", description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=["flash", "reset"])
    parser.add_argument("--log-dir", type=Path,
                        help="flash: the target's log directory")
    parser.add_argument("--log-root", type=Path,
                        help="reset: the tree's rtt_log")
    parser.add_argument("--tool", required=True, help="uc_log_probe_tool")
    parser.add_argument("--args-file", required=True,
                        help="the target's <target>.printer_args")
    parser.add_argument("--line", action="store_true",
                        help="reset: through the reset line")
    args = parser.parse_args(argv)

    try:
        mine = where_of_file(Path(args.args_file))
    except OSError as e:
        print(f"{args.args_file}: {e.strerror}", file=sys.stderr)
        return 2

    if args.command == "flash":
        if args.log_dir is None:
            parser.error("flash: --log-dir")
        control = serving(args.log_dir)
        if control is not None:
            try:
                changes = usable(control, mine)
            except Refused as why:
                print(f"not flashed: the printer of {args.log_dir} {why}, "
                      f"{Path(args.args_file).name} names {mine.text} - through that printer the image would go to "
                      "the board on ITS probe. Connect it back in its window, or stop it, and flash again",
                      file=sys.stderr)
                return 1
            return through_printer(control, req_flash(changes), FLASH_TIMEOUT, "flashed", args.log_dir)
        return run_tool(args.tool, "flash", args.args_file, more)

    found = None
    if args.log_dir is not None:
        control = serving(args.log_dir)
        if control is not None:
            try:
                found = (args.log_dir, control, usable(control, mine))
            except Refused:
                pass    # another board's: the tree may have one of this board's
    if found is None and args.log_root is not None:
        found = printer_of_tree(args.log_root, mine)
    if found is not None:
        return through_printer(found[1], req_reset(line=args.line, changes=found[2]), RESET_TIMEOUT,
                               "reset through the reset line" if args.line else "reset", found[0])
    return run_tool(args.tool, "reset", args.args_file, (["--line"] if args.line else []) + more)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
