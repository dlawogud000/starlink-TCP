#!/usr/bin/env python3
"""Run RedHAT experiments sequentially in enoN/wifiN/starlinkN folders.

Place this file next to redhat_auto_monitor.py, or pass --monitor PATH.
Example:
  python3 run_monitor_experiments.py --ethernet-interface eno1 \
      --wifi-interface wlx88366cfcbf65 --starlink-interface enx588694fda289 \
      --runs 10 --duration 300

Default --only auto runs Ethernet and Wi-Fi, plus Starlink when configured.
--only both retains the original Ethernet/Wi-Fi pair. Use --only starlink to
run only Starlink, or --only all to require all three interfaces.

Arguments after -- are forwarded to the monitor (for example --manage-enable).
Kernel control is enabled only when that monitor option is explicitly supplied.
Only the selected interface is probed; this does not change routing or connect Wi-Fi.
"""

from __future__ import annotations

import argparse
import datetime as dt
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import time


def timestamp() -> str:
    return dt.datetime.now().astimezone().isoformat(timespec="seconds")


def allocate_folder(root: Path, prefix: str) -> Path:
    """Use the next number; atomic mkdir prevents collisions with another run."""
    root.mkdir(parents=True, exist_ok=True)
    pattern = re.compile(re.escape(prefix) + r"(\d+)$")
    numbers = [int(m.group(1)) for entry in root.iterdir()
               if (m := pattern.fullmatch(entry.name))]
    number = max(numbers, default=0) + 1
    while True:
        folder = root / f"{prefix}{number}"
        try:
            folder.mkdir()
            return folder
        except FileExistsError:
            number += 1


def stop_monitor(proc: subprocess.Popen, grace: float) -> bool:
    """Give SIGINT a chance to close CSVs and render the final interval plot."""
    forced = False
    if proc.poll() is None:
        try:
            os.killpg(proc.pid, signal.SIGINT)
        except ProcessLookupError:
            pass
        try:
            proc.wait(timeout=grace)
        except subprocess.TimeoutExpired:
            forced = True
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            proc.wait()
    return forced


def run_one(args: argparse.Namespace, prefix: str, interface: str) -> tuple[str, Path]:
    folder = allocate_folder(args.output_dir, prefix)
    command = [args.python, "-u", str(args.monitor),
               "--interface", interface,
               "--probe-interval-ms", str(args.probe_interval_ms),
               "--gap-factor", str(args.gap_factor),
               "--interval-log-target", str("8.8.8.8"),
               "--log", str(folder / "redhat_auto_monitor.csv"),
               "--interval-log", str(folder / "interval.csv"),
               "--interval-plot", str(folder / "interval.png"),
               *args.monitor_args]
    metadata = {
        "interface": interface, "label": prefix, "started_at": timestamp(),
        "duration_limit_s": args.duration, "command": command,
        "status": "running", "console_log": "console.log",
    }
    meta_path = folder / "experiment.json"
    meta_path.write_text(json.dumps(metadata, ensure_ascii=False, indent=2) + "\n")
    print(f"[RUN] {interface} -> {folder}", flush=True)
    proc = None
    started = time.monotonic()
    interrupted = False
    try:
        with (folder / "console.log").open("w") as console:
            proc = subprocess.Popen(command, stdout=console, stderr=subprocess.STDOUT,
                                    start_new_session=True)
            try:
                proc.wait(timeout=args.duration if args.duration > 0 else None)
                metadata["status"] = (
                    "completed" if proc.returncode == 0 else
                    "learning_timeout" if proc.returncode == 3 else "monitor_error")
            except subprocess.TimeoutExpired:
                metadata["status"] = "duration_reached"
                metadata["forced_stop"] = stop_monitor(proc, args.stop_grace)
            except KeyboardInterrupt:
                interrupted = True
                metadata["status"] = "interrupted"
                metadata["forced_stop"] = stop_monitor(proc, args.stop_grace)
    except OSError as exc:
        metadata["status"] = "launch_error"
        metadata["error"] = str(exc)
    finally:
        metadata["ended_at"] = timestamp()
        metadata["elapsed_s"] = round(time.monotonic() - started, 3)
        metadata["returncode"] = proc.returncode if proc is not None else None
        metadata["files"] = sorted(p.name for p in folder.iterdir())
        meta_path.write_text(json.dumps(metadata, ensure_ascii=False, indent=2) + "\n")
    print(f"[DONE] {folder.name}: {metadata['status']}", flush=True)
    if interrupted:
        raise KeyboardInterrupt
    return metadata["status"], folder


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter,
                                allow_abbrev=False)
    p.add_argument("--monitor", type=Path,
                   default=Path(__file__).resolve().with_name("redhat_auto_monitor.py"))
    p.add_argument("--python", default=sys.executable)
    p.add_argument("--ethernet-interface", default="eno1")
    p.add_argument("--wifi-interface", help="Actual Wi-Fi NIC name, e.g. wlx88366cfcbf65")
    p.add_argument("--starlink-interface", help="Starlink-connected NIC, e.g. enx588694fda289")
    p.add_argument("--only", choices=["auto", "both", "all", "ethernet", "wifi", "starlink"],
                   default="auto",
                   help="auto: Ethernet/Wi-Fi plus configured Starlink; both: Ethernet/Wi-Fi; all: all three")
    p.add_argument("--runs", type=int, default=1, help="Runs per selected interface")
    p.add_argument("--duration", type=float, default=300,
                   help="Maximum seconds per run; 0 means no duration limit")
    p.add_argument("--pause", type=float, default=5, help="Seconds between experiments")
    p.add_argument("--stop-grace", type=float, default=30,
                   help="Seconds allowed for CSV/plot cleanup after SIGINT")
    p.add_argument("--output-dir", type=Path, default=Path("monitor_runs"))
    p.add_argument("--probe-interval-ms", type=float, default=50)
    p.add_argument("--gap-factor", type=float, default=1.6)
    p.add_argument("monitor_args", nargs=argparse.REMAINDER,
                   help="Monitor arguments after --")
    args = p.parse_args()
    if args.monitor_args[:1] == ["--"]:
        args.monitor_args = args.monitor_args[1:]
    modes = {
        "auto": ["ethernet", "wifi"] + (["starlink"] if args.starlink_interface is not None else []),
        "both": ["ethernet", "wifi"],
        "all": ["ethernet", "wifi", "starlink"],
        "ethernet": ["ethernet"], "wifi": ["wifi"], "starlink": ["starlink"],
    }
    profiles = {
        "ethernet": ("eno", args.ethernet_interface),
        "wifi": ("wifi", args.wifi_interface),
        "starlink": ("starlink", args.starlink_interface),
    }
    args.selected = []
    for mode in modes[args.only]:
        prefix, interface = profiles[mode]
        if not interface or not interface.strip():
            p.error(f"--{mode}-interface is required when {mode} is selected")
        args.selected.append((prefix, interface))
    if len({interface for _, interface in args.selected}) != len(args.selected):
        p.error("Selected Ethernet, Wi-Fi and Starlink interfaces must be different")
    if (args.runs < 1 or args.duration < 0 or args.pause < 0 or args.stop_grace <= 0
            or args.probe_interval_ms <= 0 or args.gap_factor <= 0):
        p.error("runs must be >= 1; timing and threshold parameters must be valid")
    owned = ["--interface", "--log", "--interval-log", "--interval-plot"]
    for arg in args.monitor_args:
        name = arg.split("=", 1)[0]
        if name.startswith("--") and any(option.startswith(name) for option in owned):
            p.error(f"{name} is managed by this launcher and cannot be forwarded")
    args.monitor = args.monitor.expanduser().resolve()
    args.output_dir = args.output_dir.expanduser().resolve()
    if not args.monitor.is_file():
        p.error(f"monitor file does not exist: {args.monitor}")
    return args


def main() -> int:
    args = parse_args()
    selected = args.selected
    errors = 0
    try:
        for round_index in range(args.runs):
            for index, (prefix, interface) in enumerate(selected):
                status, _ = run_one(args, prefix, interface)
                errors += status in ("monitor_error", "launch_error")
                if round_index != args.runs - 1 or index != len(selected) - 1:
                    time.sleep(args.pause)
    except KeyboardInterrupt:
        print("[STOP] Interrupted; no further experiments will start.", flush=True)
        return 130
    return 1 if errors else 0


if __name__ == "__main__":
    raise SystemExit(main())
