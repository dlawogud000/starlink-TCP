#!/usr/bin/env python3
"""Plot RedHAT monitor ping reply intervals from one experiment result directory.

Expected usage from run_experiment.sh::

    python3 "$BASE_DIR/graph/redhat_ping_interval.py" "$OUT_DIR" \
        > "$OUT_DIR/plot_redhat_ping_interval.stdout.log" 2>&1 || true

The RedHAT monitor writes a dedicated interval CSV for 1.1.1.1.  Depending on
which runner moved the monitor artifacts, the result directory may contain one
of these names:

    ping_1.1.1.1_interval.csv
    redhat_monitor_1.1.1.1_interval.csv

This script checks both names and then falls back to a conservative glob search.
It writes, by default:

    <OUT_DIR>/ping_1.1.1.1_interval.png

The monitor intentionally has no interval samples while ACTIVE_SLEEP is in use,
so this script uses a scatter plot and does not connect samples across probe
suspension gaps.
"""

from __future__ import annotations

import argparse
import csv
import math
import sys
from pathlib import Path
from typing import List, Optional, Tuple


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser()
    p.add_argument(
        "result_dir",
        help="Experiment result directory (OUT_DIR).",
    )
    p.add_argument(
        "--target",
        default="1.1.1.1",
        help="Target address represented by the interval log (default: 1.1.1.1).",
    )
    p.add_argument(
        "--input",
        default=None,
        help="Explicit interval CSV path. If omitted, search inside result_dir.",
    )
    p.add_argument(
        "--output",
        default=None,
        help="Explicit PNG path. Default: <result_dir>/ping_<target>_interval.png",
    )
    p.add_argument(
        "--dpi",
        type=int,
        default=180,
        help="Output PNG DPI (default: 180).",
    )
    p.add_argument(
        "--point-size",
        type=float,
        default=2.0,
        help="Scatter point size (default: 2.0).",
    )
    p.add_argument(
        "--ymax",
        type=float,
        default=None,
        help="Optional y-axis maximum in seconds.",
    )
    return p.parse_args()


def safe_target_name(target: str) -> str:
    return "".join(c if (c.isalnum() or c in "._-") else "_" for c in target)


def find_interval_csv(result_dir: Path, target: str) -> Optional[Path]:
    """Find the dedicated interval CSV without accidentally selecting POP logs."""
    safe = safe_target_name(target)

    # preferred = [
    #     result_dir / f"ping_{safe}_interval.csv",
    #     result_dir / f"redhat_monitor_{safe}_interval.csv",
    #     result_dir / f"{safe}_interval.csv",
    # ]
    preferred = [
        result_dir / f"interval.csv",
        result_dir / f"redhat_monitor_{safe}_interval.csv",
        result_dir / f"{safe}_interval.csv",
    ]

    for path in preferred:
        if path.is_file():
            return path

    # Conservative direct-directory fallbacks first.
    direct_patterns = [
        f"*{safe}*interval*.csv",
        f"*interval*{safe}*.csv",
    ]
    matches: List[Path] = []
    for pattern in direct_patterns:
        matches.extend(p for p in result_dir.glob(pattern) if p.is_file())

    # De-duplicate while preserving deterministic ordering.
    matches = sorted(set(matches))
    if len(matches) == 1:
        return matches[0]
    if len(matches) > 1:
        print(
            "[WARN] multiple candidate interval CSV files found; using first: "
            + ", ".join(str(p.name) for p in matches),
            file=sys.stderr,
        )
        return matches[0]

    # Last resort: recursive search, useful if the monitor artifacts were left
    # in a subdirectory of OUT_DIR by a custom runner.
    recursive = sorted(
        p
        for p in result_dir.rglob("*.csv")
        if safe in p.name and "interval" in p.name.lower()
    )
    if recursive:
        if len(recursive) > 1:
            print(
                "[WARN] multiple recursive interval CSV files found; using first: "
                + ", ".join(str(p.relative_to(result_dir)) for p in recursive),
                file=sys.stderr,
            )
        return recursive[0]

    return None


def read_interval_csv(path: Path) -> Tuple[List[float], List[float], List[str]]:
    """Return elapsed seconds, interval seconds, and probe modes.

    The current monitor CSV contains:
      wall_time, reply_epoch, elapsed_s, interval_s, interval_ms, probe_mode

    Some fallback handling is included so older interval files remain usable.
    """
    elapsed: List[float] = []
    intervals: List[float] = []
    modes: List[str] = []

    first_epoch: Optional[float] = None

    with path.open("r", newline="", errors="ignore") as f:
        reader = csv.DictReader(f)
        if reader.fieldnames is None:
            raise RuntimeError(f"CSV has no header: {path}")

        for row in reader:
            # Interval value: prefer seconds, fall back to milliseconds.
            y: Optional[float] = None
            try:
                raw = row.get("interval_s")
                if raw not in (None, ""):
                    y = float(raw)
                else:
                    raw_ms = row.get("interval_ms")
                    if raw_ms not in (None, ""):
                        y = float(raw_ms) / 1000.0
            except (TypeError, ValueError):
                y = None

            if y is None or not math.isfinite(y) or y <= 0:
                continue

            # X value: prefer monitor-relative elapsed_s.
            x: Optional[float] = None
            try:
                raw_elapsed = row.get("elapsed_s")
                if raw_elapsed not in (None, ""):
                    x = float(raw_elapsed)
            except (TypeError, ValueError):
                x = None

            # Older/fallback files can derive elapsed time from reply_epoch.
            if x is None or not math.isfinite(x):
                try:
                    epoch = float(row.get("reply_epoch", ""))
                except (TypeError, ValueError):
                    continue
                if not math.isfinite(epoch):
                    continue
                if first_epoch is None:
                    first_epoch = epoch
                x = epoch - first_epoch

            if not math.isfinite(x):
                continue

            elapsed.append(x)
            intervals.append(y)
            modes.append(row.get("probe_mode", ""))

    return elapsed, intervals, modes


def main() -> int:
    args = parse_args()
    result_dir = Path(args.result_dir).expanduser().resolve()

    if not result_dir.is_dir():
        print(f"[ERROR] result directory not found: {result_dir}", file=sys.stderr)
        return 2

    if args.input:
        csv_path = Path(args.input).expanduser()
        if not csv_path.is_absolute():
            csv_path = result_dir / csv_path
        csv_path = csv_path.resolve()
    else:
        found = find_interval_csv(result_dir, args.target)
        if found is None:
            print(
                f"[WARN] no ping interval CSV for {args.target} found in {result_dir}",
                file=sys.stderr,
            )
            return 0
        csv_path = found

    if not csv_path.is_file():
        print(f"[WARN] interval CSV not found: {csv_path}", file=sys.stderr)
        return 0

    safe = safe_target_name(args.target)
    if args.output:
        out_path = Path(args.output).expanduser()
        if not out_path.is_absolute():
            out_path = result_dir / out_path
        out_path = out_path.resolve()
    else:
        out_path = result_dir / f"ping_{safe}_interval.pdf"

    try:
        elapsed_s, interval_s, modes = read_interval_csv(csv_path)
    except Exception as e:
        print(f"[ERROR] failed to read {csv_path}: {e}", file=sys.stderr)
        return 1

    if not elapsed_s:
        print(f"[WARN] no valid interval samples in {csv_path}", file=sys.stderr)
        return 0

    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except Exception as e:
        print(f"[ERROR] matplotlib is required to draw the graph: {e}", file=sys.stderr)
        return 1

    out_path.parent.mkdir(parents=True, exist_ok=True)

    fig, ax = plt.subplots(figsize=(5, 3))

    # Scatter is deliberate: ACTIVE_SLEEP creates time ranges in which the
    # monitor does not send ping, so connecting points would draw misleading
    # lines across those gaps.
    ax.scatter(elapsed_s, interval_s, s=args.point_size)

    ax.set_xlabel("Elapsed time (s)")
    ax.set_ylabel("Ping reply interval (s)")
    #ax.set_title(f"Ping reply interval to {args.target}")
    ax.grid(True, alpha=0.3)

    ax.set_xlim(left=30)
    ax.set_xlim(right=120)

    if args.ymax is not None and args.ymax > 0:
        ax.set_ylim(bottom=0, top=args.ymax)
    else:
        ax.set_ylim(bottom=0)

    fig.tight_layout()
    fig.savefig(out_path, dpi=max(50, args.dpi), bbox_inches="tight")
    plt.close(fig)

    print(f"[INFO] interval CSV : {csv_path}")
    print(f"[INFO] samples      : {len(interval_s)}")
    print(f"[INFO] interval mean: {sum(interval_s) / len(interval_s):.6f} s")
    print(f"[INFO] interval max : {max(interval_s):.6f} s")
    print(f"[INFO] saved plot   : {out_path}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
