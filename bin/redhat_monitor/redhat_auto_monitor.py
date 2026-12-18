#!/usr/bin/env python3
"""
RedHAT automatic periodic-disruption detector / controller (state-machine hardened).

Goals
-----
1) Make no Starlink-specific assumption about a 15 s period.
2) Discover candidate probe targets from traceroute plus user-provided/public targets.
3) Probe several targets concurrently.
4) Detect repeated access-path disruption candidates from response-interval gaps.
5) Cross-check events across targets.
6) Learn the dominant period without knowing it in advance.
7) Program the existing RedHAT sysctls only after the pattern is stable.
8) While active, only resynchronize phase with events consistent with the learned lattice.
9) Log cross-target common events exactly once for later detector evaluation.
10) Optionally force all probes through a user-selected Linux interface.
11) Record the real monitor start time in the CSV for correct activation-delay evaluation.
12) Fit offset robustly at the newest supported cycle.
13) Confirm future cycles before enabling kernel control.
14) Relearn after a failed time-bounded confirmation/validation session.
15) Apply a short reactivation cooldown after a disable to avoid state flapping.
16) Require stable good fits; lock a jointly fitted, quantized period.
17) Never rewrite period_ms while ACTIVE.
18) Resynchronize only offset_ms when phase error exceeds a threshold and cooldown.
19) Return to LEARNING after sustained fundamental-period mismatch.
20) Limit probe suspension according to period uncertainty.

Fit CSV semantics: fit_ratio is excess phase support under a simple background
model; one-cycle is observed consecutive-cycle coverage, score also weights
cycle occupancy. These values are not posterior probabilities. Existing CLI,
CSV headers, ping parsing and sysctl names are preserved. --skip-penalty remains
accepted for compatibility; the lattice estimator uses occupancy instead.
ACTIVE_CONFIRM is a provisional model; kernel control begins after confirmation.

This program assumes the current kernel implementation uses:
  net.ipv4.tcp_leo_rwnd_enable
  net.ipv4.tcp_leo_rwnd_period_ms
  net.ipv4.tcp_leo_rwnd_offset_ms

The existing RedHAT phase function interprets offset_ms as the real-time epoch
modulo period at the reconfiguration boundary.
"""

from __future__ import annotations

import argparse
import collections
import csv
import ipaddress
import math
import os
import re
import selectors
import shutil
import signal
import statistics
import subprocess
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Deque, Dict, Iterable, List, Optional, Sequence, Tuple


PING_TS_RE = re.compile(r"^\[(\d+(?:\.\d+)?)\]")
IP_RE = re.compile(r"\b(\d{1,3}(?:\.\d{1,3}){3})\b")


def median(xs: Sequence[float]) -> float:
    return statistics.median(xs)


def mad(xs: Sequence[float], med: Optional[float] = None) -> float:
    if not xs:
        return 0.0
    if med is None:
        med = median(xs)
    return median([abs(x - med) for x in xs])


def lattice_residual(dt: float, period: float) -> Tuple[float, int]:
    if period <= 0:
        return float("inf"), 0
    k = max(1, int(round(dt / period)))
    return abs(dt - k * period), k


@dataclass
class TargetState:
    target: str
    last_reply_ts: Optional[float] = None
    intervals: Deque[float] = field(default_factory=lambda: collections.deque(maxlen=10000))
    events: Deque[float] = field(default_factory=lambda: collections.deque(maxlen=2048))
    replies: int = 0
    candidate_count: int = 0
    common_support_count: int = 0
    recent_common_support: Deque[int] = field(
        default_factory=lambda: collections.deque(maxlen=32)
    )

    def baseline(self, min_samples: int = 50) -> Optional[Tuple[float, float]]:
        if len(self.intervals) < min_samples:
            return None
        # Use the lower 95% so previously detected large gaps do not inflate the baseline.
        vals = sorted(self.intervals)
        cut = max(min_samples, int(len(vals) * 0.95))
        core = vals[:cut]
        med = median(core)
        sigma = 1.4826 * mad(core, med)
        return med, sigma

    def add_reply(
        self,
        ts: float,
        *,
        min_baseline_samples: int,
        min_gap_ms: float,
        gap_factor: float,
        mad_sigma: float,
        merge_gap_s: float,
    ) -> Optional[Tuple[float, float, float]]:
        self.replies += 1
        if self.last_reply_ts is None:
            self.last_reply_ts = ts
            return None

        prev = self.last_reply_ts
        dt = ts - prev
        self.last_reply_ts = ts
        if dt <= 0 or dt > 10.0:
            return None

        base_before = self.baseline(min_baseline_samples)
        # Add after computing baseline so the candidate itself cannot move its own threshold.
        self.intervals.append(dt)
        if base_before is None:
            return None

        med, sigma = base_before
        threshold = max(
            min_gap_ms / 1000.0,
            gap_factor * med,
            med + mad_sigma * sigma,
        )

        if dt <= threshold:
            return None

        # Estimate onset halfway between the last reply and the next expected one.
        event_ts = prev + 0.5 * med

        if self.events and event_ts - self.events[-1] <= merge_gap_s:
            return None

        self.events.append(event_ts)
        self.candidate_count += 1
        return event_ts, dt, threshold


@dataclass
class PeriodFit:
    period_s: float
    score: float
    fit_ratio: float
    one_cycle_ratio: float
    median_residual_s: float
    p95_residual_s: float
    inliers: int
    intervals: int
    anchor_s: Optional[float] = None
    occupancy: float = 0.0
    false_alarm_probability: float = 1.0
    period_uncertainty_s: float = 0.0


def percentile(values: Sequence[float], p: float) -> float:
    if not values:
        return float("nan")
    vals = sorted(values)
    if len(vals) == 1:
        return vals[0]
    pos = (len(vals) - 1) * p / 100.0
    lo = int(math.floor(pos))
    hi = int(math.ceil(pos))
    if lo == hi:
        return vals[lo]
    frac = pos - lo
    return vals[lo] * (1.0 - frac) + vals[hi] * frac


def score_period(
    intervals: Sequence[float],
    period: float,
    tolerance_s: float,
    max_multiple: int,
    skip_penalty: float,
) -> Optional[PeriodFit]:
    residuals: List[float] = []
    ks: List[int] = []
    normalized: List[float] = []

    for dt in intervals:
        residual, k = lattice_residual(dt, period)
        if k <= max_multiple and residual <= tolerance_s:
            residuals.append(residual)
            ks.append(k)
            normalized.append(dt / k)

    if not residuals:
        return None

    fit_ratio = len(residuals) / len(intervals)
    one_cycle_ratio = sum(1 for k in ks if k == 1) / len(ks)
    mean_k = sum(ks) / len(ks)

    # Reject divisor periods (e.g., 5 s for a true 15 s periodicity) by penalizing
    # solutions that explain most adjacent intervals only as k=2,3,... multiples.
    complexity_penalty = 1.0 + skip_penalty * max(0.0, mean_k - 1.0)
    # score = fit_ratio * (0.70 + 0.30 * one_cycle_ratio) / complexity_penalty
    score = fit_ratio / complexity_penalty

    refined = median(normalized)
    # A single refinement pass usually removes grid quantization error.
    if abs(refined - period) > 1e-9:
        residuals2: List[float] = []
        ks2: List[int] = []
        for dt in intervals:
            residual, k = lattice_residual(dt, refined)
            if k <= max_multiple and residual <= tolerance_s:
                residuals2.append(residual)
                ks2.append(k)
        if residuals2:
            residuals = residuals2
            ks = ks2
            period = refined
            fit_ratio = len(residuals) / len(intervals)
            one_cycle_ratio = sum(1 for k in ks if k == 1) / len(ks)
            mean_k = sum(ks) / len(ks)
            complexity_penalty = 1.0 + skip_penalty * max(0.0, mean_k - 1.0)
            score = fit_ratio / complexity_penalty

    return PeriodFit(
        period_s=period,
        score=score,
        fit_ratio=fit_ratio,
        one_cycle_ratio=one_cycle_ratio,
        median_residual_s=median(residuals),
        p95_residual_s=percentile(residuals, 95),
        inliers=len(residuals),
        intervals=len(intervals),
    )


def _phase_cluster(events: Sequence[float], period: float, tolerance_s: float) -> float:
    """Densest circular phase window; no known period/offset is injected."""
    origin = events[0]
    phases = sorted((e - origin) % period for e in events)
    doubled = phases + [p + period for p in phases]
    left = 0
    best = (0, 0)
    for right in range(len(doubled)):
        while doubled[right] - doubled[left] > 2.0 * tolerance_s:
            left += 1
        if left >= len(phases):
            break
        if right - left + 1 > best[1] - best[0]:
            best = (left, right + 1)
    return origin + median(doubled[best[0]:best[1]])


def _slot_points(events: Sequence[float], period: float, anchor: float,
                 tolerance_s: float) -> List[Tuple[int, float]]:
    """One representative per predicted cycle, so a burst cannot add evidence."""
    slots: Dict[int, List[float]] = {}
    for e in events:
        k = int(round((e - anchor) / period))
        if abs(e - anchor - k * period) <= tolerance_s:
            slots.setdefault(k, []).append(e)
    return [(k, median(v)) for k, v in sorted(slots.items())]


def _binomial_tail(n: int, k: int, p: float) -> float:
    """Poisson-background screening approximation, not a calibrated network FAP."""
    if k <= 0:
        return 1.0
    if p <= 0:
        return 0.0
    if p >= 1:
        return 1.0
    terms = [math.lgamma(n + 1) - math.lgamma(j + 1) - math.lgamma(n - j + 1)
             + j * math.log(p) + (n - j) * math.log1p(-p)
             for j in range(k, n + 1)]
    top = max(terms)
    return min(1.0, math.exp(top) * sum(math.exp(x - top) for x in terms))


def _fit_lattice(events: Sequence[float], period: float,
                 tolerance_s: float) -> Optional[PeriodFit]:
    anchor = _phase_cluster(events, period, tolerance_s)
    points: List[Tuple[int, float]] = []
    for _ in range(3):
        points = _slot_points(events, period, anchor, tolerance_s)
        if len(points) < 3:
            return None
        # Theil-Sen slope from separated cycles. Use local coordinates to avoid
        # cancellation of large epoch timestamps. Long baselines reduce drift.
        selected = points if len(points) <= 48 else [
            points[int(i * (len(points) - 1) / 47)] for i in range(48)]
        slopes = [(b[1] - a[1]) / (b[0] - a[0])
                  for i, a in enumerate(selected) for b in selected[i + 1:]
                  if b[0] - a[0] >= 2]
        if slopes:
            period = median(slopes)
        reference = points[-1][1]
        anchor = reference + median([(e - reference) - k * period for k, e in points])
    points = _slot_points(events, period, anchor, tolerance_s)
    if len(points) < 3:
        return None
    ks = [k for k, _ in points]
    gaps = [b - a for a, b in zip(ks, ks[1:])]
    # If every observed slot is on the same coarser lattice, this candidate is
    # an unsupported divisor. Do not invent an out-of-range fundamental.
    divisor = 0
    for gap in gaps:
        divisor = math.gcd(divisor, gap)
    if divisor > 1:
        return None
    first = min(int(round((events[0] - anchor) / period)), ks[0])
    last = max(int(round((events[-1] - anchor) / period)), ks[-1])
    slots = last - first + 1
    occupancy = len(points) / slots
    span = max(events[-1] - events[0], period)
    chance = -math.expm1(-len(events) / span * 2.0 * tolerance_s)
    # fit_ratio now means estimated excess phase support, not adjacent-gap fit.
    # score combines this with cycle coverage; omissions are not k penalties.
    purity = max(0.0, 1.0 - slots * chance / len(points))
    score = purity * math.sqrt(occupancy)
    residuals = [abs(e - anchor - k * period) for k, e in points]
    # Conservative timing error floor includes finite timestamp/kernel resolution.
    sigma = max(0.001, 1.4826 * mad([e - anchor - k * period for k, e in points]))
    mean_k = sum(ks) / len(ks)
    spread = math.sqrt(sum((k - mean_k) ** 2 for k in ks))
    uncertainty = max(0.0005, 3.0 * sigma / max(1.0, spread))
    newest_anchor = anchor + ks[-1] * period
    return PeriodFit(
        period_s=period, score=score, fit_ratio=purity,
        one_cycle_ratio=sum(g == 1 for g in gaps) / len(gaps),
        median_residual_s=median(residuals),
        p95_residual_s=percentile(residuals, 95),
        inliers=len(points), intervals=slots,
        anchor_s=newest_anchor, occupancy=occupancy,
        false_alarm_probability=_binomial_tail(slots, len(points), chance),
        period_uncertainty_s=uncertainty,
    )


def estimate_period(
    events: Sequence[float], *, min_period_s: float, max_period_s: float,
    tolerance_s: float, max_multiple: int, skip_penalty: float,
) -> Optional[PeriodFit]:
    """Fit a dominant event lattice with omissions and unrelated events.

    Existing arguments/CSV columns remain available. skip_penalty is retained
    for CLI compatibility; occupancy replaces the old missing-cycle penalty.
    The analytic background test is a screening approximation. Independent
    future-cycle confirmation is still required before programming the kernel.
    """
    times = sorted(set(float(e) for e in events if math.isfinite(e)))
    if (len(times) < 6 or min_period_s <= 0 or max_period_s < min_period_s
            or tolerance_s <= 0 or min_period_s <= 4 * tolerance_s):
        return None
    sample = times if len(times) <= 96 else [
        times[int(i * (len(times) - 1) / 95)] for i in range(96)]
    span = max(times[-1] - times[0], min_period_s)
    # Pair votes include non-adjacent events. Bin width limits accumulated phase
    # quantization error; refinement below supplies sub-bin precision.
    width = max(0.0001, tolerance_s * min_period_s / (2.0 * span))
    votes: Dict[int, List[float]] = {}
    for i, start in enumerate(sample):
        for end in sample[i + 1:i + 25]:
            dt = end - start
            for multiple in range(1, max(1, max_multiple) + 1):
                candidate = dt / multiple
                if min_period_s <= candidate <= max_period_s:
                    votes.setdefault(int(round(candidate / width)), []).append(candidate)
    ranked = sorted(votes.values(), key=lambda v: (-len(v), -median(v)))[:128]
    best = None
    # Account conservatively for phase search and repeated looks within a window.
    trials = max(1, len(votes) * len(sample) * int(math.ceil(span / 5.0)))
    for values in ranked:
        fit = _fit_lattice(times, median(values), tolerance_s)
        if fit is None or not min_period_s <= fit.period_s <= max_period_s:
            continue
        fit.false_alarm_probability = min(1.0, fit.false_alarm_probability * trials)
        if fit.inliers < 6 or fit.false_alarm_probability > 0.01:
            continue
        if best is None or (fit.fit_ratio * fit.occupancy * math.sqrt(fit.inliers), fit.period_s) > (
                best.fit_ratio * best.occupancy * math.sqrt(best.inliers), best.period_s):
            best = fit
    return best


class CommonEventTracker:
    """Incremental cross-target consensus, independent of period-fit cadence.

    A finalized event is immutable. Late supporters cannot move its timestamp
    or produce another event. Epoch time groups observations; monotonic time
    controls the short settling/expiry waits.
    """

    def __init__(self, tolerance_s: float, min_targets: int, window_s: float):
        self.tolerance_s = max(0.0, tolerance_s)
        self.min_targets = max(1, min_targets)
        self.window_s = window_s
        self.pending: List[dict] = []
        self.sealed: Deque[dict] = collections.deque()

    def clear(self) -> None:
        self.pending.clear()
        self.sealed.clear()

    def _matches(self, group: dict, event: float) -> bool:
        return max(group["last"], event) - min(group["first"], event) <= self.tolerance_s

    def add(self, target: str, event: float, observed_mono: float) -> None:
        if not math.isfinite(event):
            return
        # Use the same maximum-span test for open and finalized events.
        # No rounded median timestamp is used as an event identity.
        if any(self._matches(group, event) for group in self.sealed):
            return
        matching = [group for group in self.pending if self._matches(group, event)]
        if matching:
            group = min(matching, key=lambda g: abs(event - median(list(g["targets"].values()))))
            if target not in group["targets"]:
                group["targets"][target] = event
                group["first"] = min(group["first"], event)
                group["last"] = max(group["last"], event)
        else:
            self.pending.append({"first": event, "last": event,
                                 "observed": observed_mono, "targets": {target: event}})

    def ready(self, now_epoch: float, now_mono: float) -> List[Tuple[float, int, Tuple[str, ...]]]:
        cutoff = now_epoch - self.window_s
        while self.sealed and self.sealed[0]["last"] < cutoff:
            self.sealed.popleft()
        emitted = []
        remaining = []
        settle = self.tolerance_s if self.min_targets > 1 else 0.0
        # A candidate's event time precedes its reply/observation time. Leave
        # unmatched candidates available for slow replies from other targets.
        expire = max(10.0, 2.0 * settle)
        for group in self.pending:
            age = now_mono - group["observed"]
            if group["last"] < cutoff:
                continue
            if len(group["targets"]) >= self.min_targets and now_mono >= group["observed"] + settle:
                supporters = tuple(sorted(group["targets"]))
                record = (median(list(group["targets"].values())), len(supporters), supporters)
                group["record"] = record
                self.sealed.append(group)
                emitted.append(record)
            elif age <= expire:
                remaining.append(group)
        self.pending = remaining
        # Replies may arrive out of event-time order.
        self.sealed = collections.deque(sorted(self.sealed, key=lambda g: g["last"]))
        return sorted(emitted)

    def history(self, now_epoch: float) -> List[Tuple[float, int, Tuple[str, ...]]]:
        cutoff = now_epoch - self.window_s
        return sorted(group["record"] for group in self.sealed
                      if group["record"][0] >= cutoff)

    def timeout(self, now_mono: float, maximum: float = 0.25) -> float:
        settle = self.tolerance_s if self.min_targets > 1 else 0.0
        due = [group["observed"] + settle for group in self.pending
               if len(group["targets"]) >= self.min_targets]
        return min(maximum, max(0.0, min(due) - now_mono)) if due else maximum


def cluster_common_events(
    states: Dict[str, TargetState],
    targets: Sequence[str],
    *,
    now: float,
    window_s: float,
    tolerance_s: float,
    min_targets: int,
) -> List[Tuple[float, int, Tuple[str, ...]]]:

    points: List[Tuple[float, str]] = []
    cutoff = now - window_s

    for target in targets:
        st = states[target]

        for ts in st.events:
            if ts >= cutoff:
                points.append((ts, target))

    points.sort()

    if not points:
        return []

    clusters: List[List[Tuple[float, str]]] = []
    cur: List[Tuple[float, str]] = [points[0]]

    for point in points[1:]:
        if point[0] - cur[0][0] <= tolerance_s:
            cur.append(point)
        else:
            clusters.append(cur)
            cur = [point]

    clusters.append(cur)

    out: List[
        Tuple[float, int, Tuple[str, ...]]
    ] = []

    for cluster in clusters:
        supporters = tuple(
            sorted(set(t for _, t in cluster))
        )

        if len(supporters) < min_targets:
            continue

        per_target: Dict[str, float] = {}

        for ts, target in cluster:
            per_target.setdefault(target, ts)

        center = median(
            list(per_target.values())
        )

        out.append(
            (
                center,
                len(per_target),
                tuple(sorted(per_target)),
            )
        )

    return out


def phase_residual(event: float, anchor: float, period: float) -> float:
    if period <= 0:
        return float("inf")
    k = round((event - anchor) / period)
    return abs(event - (anchor + k * period))


def signed_phase_error(event: float, anchor: float, period: float) -> Tuple[float, float]:
    """Return (signed_error_s, predicted_event_s) on the locked periodic lattice."""
    if period <= 0:
        return float("inf"), float("nan")
    k = round((event - anchor) / period)
    predicted = anchor + k * period
    return event - predicted, predicted


def choose_initial_anchor(events: Sequence[float], period: float, tolerance_s: float) -> Optional[float]:
    """Robust phase estimate at the newest supported cycle, at a fixed period."""
    if len(events) < 6 or period <= 0:
        return None
    times = sorted(events)
    anchor = _phase_cluster(times, period, tolerance_s)
    points = _slot_points(times, period, anchor, tolerance_s)
    if len(points) < 6:
        return None
    reference = points[-1][1]
    anchor = reference + median([(e - reference) - k * period for k, e in points])
    return anchor + points[-1][0] * period


def normalize_confirmed_period(
    events: Sequence[float], period: float, anchor: float, uncertainty: float,
    tolerance: float, min_events: int, lower: float, upper: float,
) -> Tuple[float, float]:
    """Snap confirmed periods within 6 ms of a tenth, preserving cycle support."""
    candidate = round(period, 1)
    shift = abs(candidate - period)
    if (not lower <= candidate <= upper or candidate <= 0 or not shift
            or shift > 0.006 + 1e-12):
        return period, anchor

    # Keep the same supported cycles so rounding cannot hide a missed cycle.
    points = _slot_points(events, period, anchor, tolerance)
    if len(points) < max(6, min_events):
        return period, anchor
    offsets = [e - anchor - k * candidate for k, e in points]
    correction = median(offsets)
    if any(abs(offset - correction) > tolerance for offset in offsets):
        return period, anchor
    return candidate, anchor + correction + points[-1][0] * candidate


def newest_phase_consistent_event(
    events: Sequence[float],
    anchor: float,
    period: float,
    tolerance_s: float,
) -> Optional[float]:
    """Return the newest event that lies on the learned phase lattice."""
    valid = [
        e
        for e in events
        if phase_residual(e, anchor, period) <= tolerance_s
    ]
    return max(valid) if valid else None


def discover_route_hops(
    destination: str,
    max_hops: int,
    timeout_s: float,
    interface: Optional[str] = None,
) -> List[str]:
    traceroute = shutil.which("traceroute")
    if not traceroute:
        return []

    cmd = [
        traceroute,
        "-n",
        "-q", "1",
        "-w", str(timeout_s),
        "-m", str(max_hops),
    ]

    if interface:
        cmd += ["-i", interface]

    cmd.append(destination)
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=max_hops * timeout_s + 3)
    except (OSError, subprocess.SubprocessError):
        return []

    hops: List[str] = []
    for line in proc.stdout.splitlines()[1:]:
        m = IP_RE.search(line)
        if not m:
            continue
        ip = m.group(1)
        try:
            ipaddress.ip_address(ip)
        except ValueError:
            continue
        if ip not in hops:
            hops.append(ip)
    return hops


def unique(items: Iterable[str]) -> List[str]:
    out: List[str] = []
    seen = set()
    for x in items:
        if not x or x in seen:
            continue
        seen.add(x)
        out.append(x)
    return out


def build_probe_targets(args: argparse.Namespace) -> List[str]:
    explicit = list(args.target or [])
    bootstraps = list(args.bootstrap or [])

    all_hops: List[str] = []

    if args.discover_hops:
        for bootstrap in bootstraps:
            hops = discover_route_hops(
                bootstrap,
                args.traceroute_hops,
                args.traceroute_timeout,
                args.interface,
            )

            if hops:
                print(
                    f"[DISCOVERY] traceroute {bootstrap}: "
                    + ", ".join(hops)
                )

                usable = hops[
                    args.skip_route_hops:
                ]

                all_hops.extend(
                    usable[: args.max_route_targets]
                )

    selected_hops = unique(all_hops)

    # Keep the interval-logging endpoint in the actual probe set.
    # Putting it first also prevents max_targets truncation from dropping it.
    targets = unique(
        [args.interval_log_target]
        + explicit
        + bootstraps
        + selected_hops
    )

    return targets[: args.max_targets]


def start_ping(
    target: str,
    interval_s: float,
    interface: Optional[str] = None,
) -> subprocess.Popen:
    ping = shutil.which("ping")
    if not ping:
        raise RuntimeError("ping command not found")

    cmd = [ping, "-D", "-n", "-i", str(interval_s), "-W", "1"]

    if interface:
        cmd += ["-I", interface]

    cmd.append(target)
    if shutil.which("stdbuf"):
        cmd = ["stdbuf", "-oL"] + cmd
    return subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        bufsize=1,
    )


def sysctl_write(name: str, value: int, dry_run: bool) -> None:
    print(f"[SYSCTL] {name}={value}")
    if dry_run:
        return
    proc = subprocess.run(
        ["sysctl", "-w", f"{name}={value}"],
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        raise RuntimeError(proc.stderr.strip() or proc.stdout.strip())



def program_redhat(period_s: float, anchor_epoch_s: float,prediction_guard_ms: Optional[int], dry_run: bool) -> Tuple[int, int]:
    period_ms = max(1, int(round(period_s * 1000.0)))
    anchor_ms = int(round(anchor_epoch_s * 1000.0))
    offset_ms = anchor_ms % period_ms
    # Set timing first; enable last so there is no interval with mixed parameters.
    sysctl_write("net.ipv4.tcp_leo_rwnd_period_ms", period_ms, dry_run)
    sysctl_write("net.ipv4.tcp_leo_rwnd_offset_ms", offset_ms, dry_run)
    if prediction_guard_ms is not None: 
        sysctl_write("net.ipv4.tcp_leo_dynamic_prediction_guard_ms", prediction_guard_ms, dry_run,)
    sysctl_write("net.ipv4.tcp_leo_rwnd_enable", 1, dry_run)
    sysctl_write("net.ipv4.tcp_leo_dynamic_enable", 1, dry_run)
    return period_ms, offset_ms


def program_redhat_phase_only(
    locked_period_s: float,
    anchor_epoch_s: float,
    dry_run: bool,
) -> int:
    """Update only the kernel phase/offset while ACTIVE."""
    period_ms = max(1, int(round(locked_period_s * 1000.0)))
    anchor_ms = int(round(anchor_epoch_s * 1000.0))
    offset_ms = anchor_ms % period_ms
    sysctl_write("net.ipv4.tcp_leo_rwnd_offset_ms", offset_ms, dry_run)
    return offset_ms


def disable_redhat(dry_run: bool) -> None:
    sysctl_write("net.ipv4.tcp_leo_rwnd_enable", 0, dry_run)
    sysctl_write("net.ipv4.tcp_leo_dynamic_enable", 0, dry_run)

def compute_prediction_guard_ms(
    errors_ms: Sequence[float],
    safety_ms: float,
    min_ms: int,
    max_ms: int,
) -> int:
    if not errors_ms:
        return min_ms

    q95 = percentile(errors_ms, 95)

    guard = int(math.ceil(
        q95 + safety_ms
    ))

    return max(
        min_ms,
        min(max_ms, guard),
    )

def target_participation_ratio(
    st: TargetState,
) -> float:
    if not st.recent_common_support:
        return 0.0

    return (
        sum(st.recent_common_support)
        / len(st.recent_common_support)
    )

def choose_active_targets(
    states: Dict[str, TargetState],
    all_targets: Sequence[str],
    bootstraps: Sequence[str],
    max_targets: int,
    min_ratio: float,
) -> List[str]:

    scored = []

    for target in all_targets:
        st = states[target]

        ratio = target_participation_ratio(st)

        if ratio < min_ratio:
            continue

        scored.append(
            (
                ratio,
                st.common_support_count,
                target,
            )
        )

    scored.sort(reverse=True)

    selected: List[str] = []

    # Keep at least one stable public endpoint.
    endpoint_candidates = [
        item
        for item in scored
        if item[2] in bootstraps
    ]

    if endpoint_candidates:
        selected.append(
            endpoint_candidates[0][2]
        )

    for _, _, target in scored:
        if target in selected:
            continue

        selected.append(target)

        if len(selected) >= max_targets:
            break

    return selected



def reset_probe_session(states: Dict[str, TargetState], targets: Sequence[str]) -> None:
    """Reset only reply-edge state before (re)starting probes.

    Keep the long-term interval baseline and historical events; the former lets a
    short validation become useful immediately, while the analysis window filters
    old events naturally.  Resetting last_reply_ts prevents the first reply after
    a long sleep from being interpreted as one huge gap.
    """
    for target in targets:
        if target in states:
            states[target].last_reply_ts = None


def start_probe_processes(
    targets: Sequence[str],
    interval_s: float,
    interface: Optional[str],
    selector: selectors.BaseSelector,
    procs: Dict[int, Tuple[str, subprocess.Popen]],
) -> int:
    """Start ping processes for targets not already running."""
    running = {target for target, _proc in procs.values()}
    started = 0
    for target in targets:
        if target in running:
            continue
        try:
            proc = start_ping(target, interval_s, interface)
        except Exception as e:
            print(f"[WARN] failed to start ping for {target}: {e}")
            continue
        assert proc.stdout is not None
        selector.register(proc.stdout, selectors.EVENT_READ, target)
        procs[proc.pid] = (target, proc)
        started += 1
    return started


def stop_probe_processes(
    procs: Dict[int, Tuple[str, subprocess.Popen]],
    selector: selectors.BaseSelector,
) -> None:
    """Stop all currently running ping processes and unregister their pipes."""
    for _pid, (_target, proc) in list(procs.items()):
        if proc.stdout is not None:
            try:
                selector.unregister(proc.stdout)
            except Exception:
                pass
        try:
            proc.terminate()
        except OSError:
            pass

    for _pid, (_target, proc) in list(procs.items()):
        try:
            proc.wait(timeout=1.0)
        except subprocess.TimeoutExpired:
            try:
                proc.kill()
                proc.wait(timeout=1.0)
            except Exception:
                pass
    procs.clear()


def plot_interval_log(csv_path: Path, plot_path: Path, target: str) -> None:
    """Render reply-arrival interval vs monitor elapsed time.

    The CSV deliberately does not record the long ACTIVE_SLEEP suspension as one
    artificial interval because reset_probe_session() clears last_reply_ts before
    probes restart.  Thus plotted samples correspond only to intervals actually
    observed while ping for this target was running.
    """
    if not csv_path.exists():
        print(f"[WARN] interval log not found: {csv_path}")
        return

    elapsed_s: List[float] = []
    interval_s: List[float] = []

    try:
        with csv_path.open("r", newline="") as f:
            reader = csv.DictReader(f)
            for row in reader:
                try:
                    x = float(row["elapsed_s"])
                    y = float(row["interval_s"])
                except (KeyError, TypeError, ValueError):
                    continue
                if math.isfinite(x) and math.isfinite(y) and y > 0:
                    elapsed_s.append(x)
                    interval_s.append(y)
    except OSError as e:
        print(f"[WARN] failed to read interval log for plotting: {e}")
        return

    if not elapsed_s:
        print(f"[WARN] no {target} interval samples to plot")
        return

    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except Exception as e:
        print(f"[WARN] matplotlib unavailable; interval CSV was still saved: {e}")
        return

    try:
        plot_path.parent.mkdir(parents=True, exist_ok=True)
        fig, ax = plt.subplots(figsize=(10, 4))
        # Points avoid drawing misleading connecting lines across ACTIVE_SLEEP gaps.
        ax.scatter(elapsed_s, interval_s, s=2)
        ax.set_xlabel("Elapsed time (s)")
        ax.set_ylabel("Ping reply interval (s)")
        ax.set_title(f"Ping reply interval to {target}")
        ax.grid(True, alpha=0.3)
        fig.tight_layout()
        fig.savefig(plot_path, dpi=180, bbox_inches="tight")
        plt.close(fig)
        print(f"[PLOT] interval graph saved: {plot_path}")
    except Exception as e:
        print(f"[WARN] failed to create interval plot: {e}")

def initial_phase_errors_ms(
    events: Sequence[float],
    anchor: float,
    period: float,
    tolerance_s: float,
    max_samples: int,
) -> List[float]:

    valid = [
        e for e in events
        if phase_residual(e, anchor, period)
        <= tolerance_s
    ]

    # Recent samples are more representative.
    valid = sorted(valid)[-max_samples:]

    errors_ms: List[float] = []

    for event in valid:
        error_s, _ = signed_phase_error(
            event,
            anchor,
            period,
        )

        errors_ms.append(
            abs(error_s) * 1000.0
        )

    return errors_ms

def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser()
    p.add_argument(
        "--interface",
        default=None,
        help=(
            "Network interface used for ping/traceroute probes, e.g. eno1 or enp0s20f0u2. "
            "If omitted, Linux routing selects the interface."
        ),
    )
    p.add_argument("--target", action="append", help="Explicit probe target; repeatable")
    p.add_argument(
        "--bootstrap",
        action="append",
        default=None,
        help="Stable Internet endpoint used for route discovery/probing; repeatable",
    )
    p.add_argument("--discover-hops", action="store_true", default=True)
    p.add_argument("--no-discover-hops", dest="discover_hops", action="store_false")
    p.add_argument("--traceroute-hops", type=int, default=8)
    p.add_argument("--traceroute-timeout", type=float, default=0.4)
    p.add_argument("--skip-route-hops", type=int, default=1,
                   help="Skip initial traceroute hops; default 1 excludes the local Starlink router.")
    p.add_argument("--max-route-targets", type=int, default=3)
    p.add_argument("--max-targets", type=int, default=5)

    p.add_argument("--probe-interval-ms", type=float, default=50.0)
    p.add_argument("--min-baseline-samples", type=int, default=100)
    p.add_argument("--min-gap-ms", type=float, default=50.0)
    p.add_argument("--gap-factor", type=float, default=1.6)
    p.add_argument("--mad-sigma", type=float, default=6.0)
    p.add_argument("--event-merge-ms", type=float, default=500.0)
    p.add_argument("--cross-target-ms", type=float, default=100.0)
    p.add_argument("--min-targets", type=int, default=2)

    p.add_argument("--period-min", type=float, default=5.0)
    p.add_argument("--period-max", type=float, default=30.0)
    p.add_argument("--period-tolerance-ms", type=float, default=180.0)
    p.add_argument("--max-multiple", type=int, default=6)
    p.add_argument("--skip-penalty", type=float, default=0.30,
                   help="Compatibility option; lattice occupancy replaces the old skip penalty.")
    p.add_argument("--min-events", type=int, default=6)
    p.add_argument("--min-score", type=float, default=0.60)
    p.add_argument("--min-fit-ratio", type=float, default=0.70,
                   help="Minimum estimated excess phase support (not adjacent-gap coverage).")
    p.add_argument("--learn-seconds", type=float, default=120.0,
                   help="Minimum observation time before activation")
    p.add_argument("--analysis-window", type=float, default=300.0)
    p.add_argument("--analysis-every", type=float, default=5.0)

    p.add_argument("--period-lock-window", type=int, default=8,
                   help="Number of recent good period fits used for median period locking.")
    p.add_argument("--period-lock-min-fits", type=int, default=3,
                   help="Minimum number of recent good fits required before activation.")
    p.add_argument("--phase-resync-threshold-ms", type=float, default=40.0,
                   help="Rewrite offset only when consensus phase error reaches this threshold.")
    p.add_argument("--phase-resync-min-cycles", type=float, default=3.0,
                   help="Minimum locked periods between kernel phase resynchronizations.")
    p.add_argument("--phase-resync-alpha", type=float, default=1.0,
                   help="Fraction of consensus phase error applied during resynchronization.")
    p.add_argument("--period-relearn-threshold-ms", type=float, default=100.0,
                   help="Observed period deviation that counts as a fundamental-period mismatch.")
    p.add_argument("--period-relearn-count", type=int, default=5,
                   help="Consecutive structurally-good but mismatching fits before relearning.")
    p.add_argument("--reactivation-cooldown-cycles", type=float, default=2.0,
                   help="Cooldown after disabling before activation is allowed again.")
    # Retained for CLI compatibility with older runs.  In the self-suspending
    # ACTIVE design, confirmation/validation session outcomes replace the old
    # continuous lost-signature timer.
    p.add_argument("--lost-cycles", type=float, default=8.0,
                   help="Compatibility option; not used while ACTIVE probes are suspended.")
    p.add_argument("--disable-grace-cycles", type=float, default=8.0,
                   help="Compatibility option; not used while ACTIVE probes are suspended.")

    p.add_argument("--phase-consensus-window", type=int, default=5,
                   help="Recent signed phase errors retained for consensus resynchronization.")
    p.add_argument("--phase-consensus-min-events", type=int, default=3,
                   help="Minimum recent phase events required before phase resync.")
    p.add_argument("--phase-consensus-sign-ratio", type=float, default=0.80,
                   help="Required fraction of phase errors having the median's sign.")

    p.add_argument("--auto-prediction-guard", action="store_true",
                   help="Automatically derive kernel prediction guard from phase uncertainty.")
    p.add_argument("--prediction-guard-window", type=int, default=12)
    p.add_argument("--prediction-guard-safety-ms", type=float, default=15.0)
    p.add_argument("--prediction-guard-min-ms", type=int, default=20)
    p.add_argument("--prediction-guard-max-ms", type=int, default=120)
    p.add_argument("--prediction-guard-update-step-ms", type=int, default=10,
                   help="Do not rewrite the guard for changes smaller than this.")

    p.add_argument("--active-targets", type=int, default=3,
                   help="Number of best targets used during ACTIVE confirmation/validation.")
    p.add_argument("--active-min-participation", type=float, default=0.60,
                   help="Minimum learning-stage common-event participation ratio for an ACTIVE target.")

    # Self-suspending probing policy.
    p.add_argument("--active-confirm-cycles", type=float, default=5.0,
                   help="Keep probing for this many locked periods immediately after activation.")
    p.add_argument("--active-confirm-min-events", type=int, default=2,
                   help="Minimum phase-consistent events required during ACTIVE confirmation.")
    p.add_argument("--validation-interval-min", type=float, default=30.0,
                   help="While ACTIVE/SLEEP, start a short active validation this many minutes later.")
    p.add_argument("--validation-cycles", type=float, default=5.0,
                   help="Length of each periodic validation in locked periods.")
    p.add_argument("--validation-min-events", type=int, default=3,
                   help="Minimum phase-consistent events required for validation success.")

    # Diagnostics / bounded learning.
    p.add_argument("--interval-log-target", default="1.1.1.1",
                   help="Probe target whose reply intervals are written to a dedicated CSV/plot.")
    p.add_argument("--interval-log", default=None,
                   help="Path for interval CSV. Default: next to --log.")
    p.add_argument("--interval-plot", default=None,
                   help="Path for interval PNG. Default: next to --log.")
    p.add_argument("--max-learning-seconds", type=float, default=300.0,
                   help=("Maximum time allowed in one LEARNING episode before the monitor exits. "
                         "Set 0 to disable the timeout."))

    p.add_argument("--manage-enable", action="store_true",
                   help="Actually enable/disable RedHAT based on detector state")
    p.add_argument("--dry-run", action="store_true")
    p.add_argument("--log", default="redhat_auto_monitor.csv")
    args = p.parse_args()

    if args.bootstrap is None:
        args.bootstrap = ["1.1.1.1", "8.8.8.8"]

    # Defensive argument normalization.
    args.skip_route_hops = max(0, args.skip_route_hops)
    args.max_targets = max(1, args.max_targets)
    args.max_route_targets = max(0, args.max_route_targets)
    args.min_targets = max(1, args.min_targets)
    args.active_targets = max(args.min_targets, args.active_targets)
    args.period_lock_min_fits = max(1, args.period_lock_min_fits)
    args.period_lock_window = max(args.period_lock_min_fits, args.period_lock_window)
    args.phase_consensus_min_events = max(1, args.phase_consensus_min_events)
    args.phase_consensus_window = max(args.phase_consensus_min_events, args.phase_consensus_window)
    args.active_confirm_cycles = max(1.0, args.active_confirm_cycles)
    args.validation_cycles = max(1.0, args.validation_cycles)
    args.active_confirm_min_events = max(1, args.active_confirm_min_events)
    args.validation_min_events = max(1, args.validation_min_events)
    args.validation_interval_min = max(0.1, args.validation_interval_min)
    args.max_learning_seconds = max(0.0, args.max_learning_seconds)
    return args


def main() -> int:
    args = parse_args()
    targets = build_probe_targets(args)
    if not targets:
        print("ERROR: no probe targets", file=sys.stderr)
        return 2

    if args.min_targets > len(targets):
        print(f"[WARN] min-targets={args.min_targets} > targets={len(targets)}; lowering it")
        args.min_targets = len(targets)
    if args.active_targets < args.min_targets:
        args.active_targets = args.min_targets

    current_targets = list(targets)
    states = {t: TargetState(t) for t in targets}
    procs: Dict[int, Tuple[str, subprocess.Popen]] = {}
    selector = selectors.DefaultSelector()

    print("[TARGETS]", ", ".join(targets))
    print(f"[INTERFACE] forcing probes through {args.interface}" if args.interface
          else "[INTERFACE] using Linux routing/default route")
    print("[STATE] LEARNING")

    if args.manage_enable:
        try:
            disable_redhat(args.dry_run)
        except RuntimeError as e:
            print(f"ERROR: cannot disable RedHAT: {e}", file=sys.stderr)
            return 2

    reset_probe_session(states, targets)
    start_probe_processes(
        targets,
        args.probe_interval_ms / 1000.0,
        args.interface,
        selector,
        procs,
    )
    if not procs:
        print("ERROR: no ping process started", file=sys.stderr)
        selector.close()
        return 2

    stop = False

    def handle_signal(_signum, _frame):
        nonlocal stop
        stop = True

    signal.signal(signal.SIGINT, handle_signal)
    signal.signal(signal.SIGTERM, handle_signal)

    start_wall = time.time()

    log_path = Path(args.log)
    log_path.parent.mkdir(parents=True, exist_ok=True)
    log_file = log_path.open("w", newline="", buffering=1)
    writer = csv.writer(log_file)
    writer.writerow([
        "wall_time", "record", "target", "event_epoch", "gap_ms", "threshold_ms",
        "support", "period_s", "score", "fit_ratio", "p95_residual_ms",
        "state", "period_ms", "offset_ms", "observed_period_s", "locked_period_s",
        "predicted_event_epoch", "phase_error_ms", "action", "probe_mode",
    ])

    def state_label(active: bool) -> str:
        return "ACTIVE" if active else "LEARNING"

    def log_simple(now_wall: float, record: str, action: str, probe_mode: str,
                   locked_period: Optional[float] = None) -> None:
        writer.writerow([
            now_wall, record, "", "", "", "", "", "", "", "", "",
            state_label(active), "", "", "",
            f"{locked_period:.9f}" if locked_period is not None else "",
            "", "", action, probe_mode,
        ])

    safe_interval_target = re.sub(r"[^A-Za-z0-9_.-]+", "_", args.interval_log_target)
    interval_log_path = (
        Path(args.interval_log)
        if args.interval_log
        else log_path.with_name(f"{log_path.stem}_{safe_interval_target}_interval.csv")
    )
    interval_plot_path = (
        Path(args.interval_plot)
        if args.interval_plot
        else log_path.with_name(f"{log_path.stem}_{safe_interval_target}_interval.png")
    )
    interval_log_path.parent.mkdir(parents=True, exist_ok=True)
    interval_file = interval_log_path.open("w", newline="", buffering=1)
    interval_writer = csv.writer(interval_file)
    interval_writer.writerow([
        "wall_time", "reply_epoch", "elapsed_s", "interval_s", "interval_ms", "probe_mode"
    ])
    print(f"[INTERVAL] target={args.interval_log_target} csv={interval_log_path}")
    print(f"[INTERVAL] plot={interval_plot_path}")

    learning_started_wall = start_wall
    writer.writerow([
        start_wall, "start", "", "", "", "", "", "", "", "", "",
        "LEARNING", "", "", "", "", "", "", "", "LEARNING",
    ])

    # Controller state.
    active = False
    probe_mode = "LEARNING"  # LEARNING, ACTIVE_CONFIRM, ACTIVE_SLEEP, ACTIVE_VALIDATE
    locked_period: Optional[float] = None
    phase_anchor: Optional[float] = None
    last_valid_event: Optional[float] = None
    last_programmed: Optional[Tuple[int, int]] = None
    last_kernel_resync_time: Optional[float] = None
    active_since: Optional[float] = None
    last_disable_time: Optional[float] = None
    last_disabled_period: Optional[float] = None

    recent_good_period_fits: Deque[float] = collections.deque(
        maxlen=max(1, args.period_lock_window)
    )
    phase_error_history: Deque[float] = collections.deque(
        maxlen=max(1, args.phase_consensus_window)
    )
    phase_abs_error_history: Deque[float] = collections.deque(
        maxlen=max(1, args.prediction_guard_window)
    )
    last_prediction_guard_ms: Optional[int] = None
    period_mismatch_count = 0
    locked_period_uncertainty = 0.0
    locked_occupancy = 1.0
    session_valid_slots = set()

    # Probe-session state for confirmation/periodic validation.
    session_started_wall: Optional[float] = None
    session_deadline_mono: Optional[float] = None
    session_valid_events = 0
    next_validation_mono: Optional[float] = None

    common_tracker = CommonEventTracker(
        args.cross_target_ms / 1000.0, args.min_targets, args.analysis_window
    )
    next_analysis = time.monotonic() + args.analysis_every
    termination_reason = "signal-or-normal-exit"

    def reset_learning_target_stats() -> None:
        for st in states.values():
            st.common_support_count = 0
            st.recent_common_support.clear()

    def enter_learning(now_wall: float, now_mono: float, reason: str) -> None:
        nonlocal active, probe_mode, locked_period, phase_anchor, last_valid_event
        nonlocal last_programmed, last_kernel_resync_time, active_since
        nonlocal last_disable_time, last_disabled_period, period_mismatch_count
        nonlocal current_targets, session_started_wall, session_deadline_mono
        nonlocal session_valid_events, next_validation_mono, next_analysis
        nonlocal last_prediction_guard_ms, learning_started_wall

        previous_period = locked_period
        if args.manage_enable:
            disable_redhat(args.dry_run)

        active = False
        probe_mode = "LEARNING"
        locked_period = None
        phase_anchor = None
        last_valid_event = None
        last_programmed = None
        last_kernel_resync_time = None
        active_since = None
        period_mismatch_count = 0
        phase_error_history.clear()
        phase_abs_error_history.clear()
        recent_good_period_fits.clear()
        session_valid_slots.clear()
        last_prediction_guard_ms = None
        current_targets = list(targets)
        session_started_wall = None
        session_deadline_mono = None
        session_valid_events = 0
        next_validation_mono = None
        reset_learning_target_stats()
        common_tracker.clear()
        learning_started_wall = now_wall

        if previous_period is not None:
            last_disable_time = now_wall
            last_disabled_period = previous_period

        # Full LEARNING always restores active probing on all discovery targets.
        stop_probe_processes(procs, selector)
        reset_probe_session(states, targets)
        start_probe_processes(
            targets,
            args.probe_interval_ms / 1000.0,
            args.interface,
            selector,
            procs,
        )
        next_analysis = now_mono + args.analysis_every
        print(f"[STATE] LEARNING reason={reason}")
        print("[TARGETS] restored learning targets: " + ", ".join(current_targets))
        log_simple(now_wall, "relearn", reason, probe_mode, previous_period)

    def enter_sleep(now_wall: float, now_mono: float, source: str) -> None:
        nonlocal probe_mode, next_validation_mono, session_started_wall
        nonlocal session_deadline_mono, session_valid_events
        nonlocal last_programmed, last_kernel_resync_time
        nonlocal locked_period, phase_anchor, locked_period_uncertainty, locked_occupancy

        # Confirmation has already succeeded on the frozen model. Now use the
        # longer baseline to refine timing once, before the first kernel write.
        if (probe_mode == "ACTIVE_CONFIRM" and fit is not None
                and fit.inliers >= args.min_events and fit.anchor_s is not None
                and abs(fit.period_s - locked_period) <= max(
                    0.005, 3.0 * locked_period_uncertainty)):
            refined_period = max(0.001, round(fit.period_s * 1000.0) / 1000.0)
            refined_anchor = choose_initial_anchor(
                common_times, refined_period, args.period_tolerance_ms / 1000.0
            )
            if refined_anchor is not None and phase_residual(
                    refined_anchor, phase_anchor, locked_period
            ) <= args.period_tolerance_ms / 1000.0:
                locked_period = refined_period
                phase_anchor = refined_anchor
                locked_period_uncertainty = fit.period_uncertainty_s
                locked_occupancy = fit.occupancy
        elif (probe_mode == "ACTIVE_VALIDATE" and fit is not None
              and abs(fit.period_s - locked_period) < args.period_relearn_threshold_ms / 1000.0):
            locked_period_uncertainty = max(
                fit.period_uncertainty_s, abs(fit.period_s - locked_period))
            locked_occupancy = fit.occupancy

        if probe_mode == "ACTIVE_CONFIRM" and locked_period is not None and phase_anchor is not None:
            original = locked_period
            locked_period, phase_anchor = normalize_confirmed_period(
                common_times, locked_period, phase_anchor, locked_period_uncertainty,
                args.period_tolerance_ms / 1000.0, args.min_events,
                args.period_min, args.period_max,
            )
            if locked_period != original:
                print(f"[PERIOD] normalized {original:.6f}s to {locked_period:.6f}s")

        # Confirmation uses new observations before any kernel enable/write.
        if probe_mode == "ACTIVE_CONFIRM" and args.manage_enable:
            if locked_period is None or phase_anchor is None:
                raise RuntimeError("confirmation completed without a timing model")
            last_programmed = program_redhat(
                locked_period, phase_anchor, last_prediction_guard_ms, args.dry_run
            )
            last_kernel_resync_time = now_wall
        if probe_mode == "ACTIVE_CONFIRM":
            print(f"[STATE] ACTIVE confirmed period={locked_period:.6f}s anchor={phase_anchor:.6f}")
            writer.writerow([
                now_wall, "activate", "", f"{phase_anchor:.9f}", "", "", "",
                f"{locked_period:.9f}", "", "", "", "ACTIVE",
                last_programmed[0] if last_programmed else "",
                last_programmed[1] if last_programmed else "",
                f"{locked_period:.9f}", f"{locked_period:.9f}",
                "", "", "confirmed", probe_mode,
            ])
        stop_probe_processes(procs, selector)
        probe_mode = "ACTIVE_SLEEP"
        session_started_wall = None
        session_deadline_mono = None
        session_valid_events = 0
        # Cap sleep by predicted accumulated phase uncertainty. Include the
        # half-millisecond kernel period rounding bound; no 15 s assumption.
        configured_sleep = args.validation_interval_min * 60.0
        safe_sleep = ((args.period_tolerance_ms / 1000.0) * 0.5 * locked_period
                      / max(0.0005, locked_period_uncertainty + 0.0005))
        sleep_s = min(configured_sleep, max(locked_period, safe_sleep))
        next_validation_mono = now_mono + sleep_s
        print(
            f"[PROBE] suspended after {source}; next validation in "
            f"{sleep_s / 60.0:.1f} min"
        )
        log_simple(now_wall, "probe_sleep", source, probe_mode, locked_period)

    def start_validation(now_wall: float, now_mono: float) -> None:
        nonlocal probe_mode, session_started_wall, session_deadline_mono
        nonlocal session_valid_events, next_analysis

        if locked_period is None:
            enter_learning(now_wall, now_mono, "validation-without-period")
            return
        reset_probe_session(states, current_targets)
        common_tracker.clear()
        stop_probe_processes(procs, selector)
        start_probe_processes(
            current_targets,
            args.probe_interval_ms / 1000.0,
            args.interface,
            selector,
            procs,
        )
        if len(procs) < args.min_targets:
            enter_learning(now_wall, now_mono, "validation-probe-start-failure")
            return
        probe_mode = "ACTIVE_VALIDATE"
        session_started_wall = now_wall
        validation_cycles = max(args.validation_cycles,
                                math.ceil(2.0 * args.validation_min_events
                                          / max(0.2, locked_occupancy)))
        session_deadline_mono = now_mono + validation_cycles * locked_period
        session_valid_slots.clear()
        session_valid_events = 0
        phase_error_history.clear()
        phase_abs_error_history.clear()
        next_analysis = now_mono + min(args.analysis_every, 1.0)
        print(
            f"[PROBE] periodic validation started targets={','.join(current_targets)} "
            f"duration={validation_cycles * locked_period:.1f}s"
        )
        log_simple(now_wall, "validation_start", "timer", probe_mode, locked_period)

    try:
        while not stop:
            now_mono_pre = time.monotonic()
            now_wall_pre = time.time()

            # Bound every LEARNING episode.  If no stable periodic pattern is found
            # in time, exit instead of probing indefinitely.  The experiment runner
            # can then retry from a clean state.
            if (
                not active
                and args.max_learning_seconds > 0
                and now_wall_pre - learning_started_wall >= args.max_learning_seconds
            ):
                termination_reason = "learning-timeout"
                elapsed_learning = now_wall_pre - learning_started_wall
                print(
                    f"[TIMEOUT] LEARNING exceeded {args.max_learning_seconds:.1f}s "
                    f"(elapsed={elapsed_learning:.1f}s); exiting monitor"
                )
                log_simple(
                    now_wall_pre,
                    "learning_timeout",
                    f"elapsed={elapsed_learning:.3f}s",
                    probe_mode,
                    locked_period,
                )
                break

            # ACTIVE_SLEEP does no continuous probing.  Wake only for scheduled validation.
            if (
                active
                and probe_mode == "ACTIVE_SLEEP"
                and next_validation_mono is not None
                and now_mono_pre >= next_validation_mono
            ):
                start_validation(now_wall_pre, now_mono_pre)

            events_ready = selector.select(timeout=common_tracker.timeout(time.monotonic()))
            for key, _mask in events_ready:
                target = key.data
                line = key.fileobj.readline()
                if not line:
                    # A ping process died or its pipe closed.  Unregister it; later
                    # session checks decide whether enough targets remain.
                    try:
                        selector.unregister(key.fileobj)
                    except Exception:
                        pass
                    dead_pid = None
                    for pid, (t, proc) in procs.items():
                        if t == target and proc.stdout is key.fileobj:
                            dead_pid = pid
                            break
                    if dead_pid is not None:
                        _t, proc = procs.pop(dead_pid)
                        try:
                            proc.wait(timeout=0.1)
                        except Exception:
                            pass
                    print(f"[WARN] ping process ended for {target}")
                    continue

                m = PING_TS_RE.match(line)
                if not m:
                    continue
                if " bytes from " not in line:
                    continue
                ts = float(m.group(1))
                previous_reply_ts = states[target].last_reply_ts
                candidate = states[target].add_reply(
                    ts,
                    min_baseline_samples=args.min_baseline_samples,
                    min_gap_ms=args.min_gap_ms,
                    gap_factor=args.gap_factor,
                    mad_sigma=args.mad_sigma,
                    merge_gap_s=args.event_merge_ms / 1000.0,
                )

                if target == args.interval_log_target and previous_reply_ts is not None:
                    reply_interval_s = ts - previous_reply_ts
                    # Match TargetState.add_reply() validity bounds.  The first reply
                    # after a suspended probe session is excluded because
                    # reset_probe_session() clears last_reply_ts.
                    if 0 < reply_interval_s <= 10.0:
                        interval_writer.writerow([
                            time.time(),
                            f"{ts:.9f}",
                            f"{ts - start_wall:.9f}",
                            f"{reply_interval_s:.9f}",
                            f"{reply_interval_s * 1000.0:.6f}",
                            probe_mode,
                        ])

                if candidate:
                    ev, dt, threshold = candidate
                    common_tracker.add(target, ev, time.monotonic())
                    print(
                        f"[CANDIDATE] target={target} event={ev:.6f} "
                        f"gap={dt*1000:.1f}ms threshold={threshold*1000:.1f}ms"
                    )
                    writer.writerow([
                        time.time(), "candidate", target, f"{ev:.9f}", f"{dt*1000:.3f}",
                        f"{threshold*1000:.3f}", "", "", "", "", "",
                        state_label(active), "", "", "",
                        f"{locked_period:.9f}" if locked_period is not None else "",
                        "", "", "", probe_mode,
                    ])

            now_mono = time.monotonic()
            now_wall = time.time()

            # Sleeping ACTIVE state intentionally skips all stale-fit/disable logic.
            if active and probe_mode == "ACTIVE_SLEEP":
                continue

            # Publish consensus promptly; period fitting still runs on its
            # configured analysis cadence. wall_time is detection/logging time;
            # event_epoch stays the immutable estimated physical event time.
            new_common = common_tracker.ready(now_wall, now_mono)
            # Log each cross-target common event exactly once.  Participation
            # statistics are learned only in LEARNING mode.
            for event_time, support, supporters in new_common:
                supporter_text = ",".join(supporters)

                if not active:
                    for target in targets:
                        participated = 1 if target in supporters else 0
                        states[target].recent_common_support.append(participated)
                        if participated:
                            states[target].common_support_count += 1

                print(
                    f"[COMMON] event={event_time:.6f} support={support} "
                    f"targets={supporter_text} detected_at={now_wall:.6f} "
                    f"delay_ms={(now_wall - event_time) * 1000.0:.1f}"
                )
                writer.writerow([
                    now_wall, "common", supporter_text, f"{event_time:.9f}", "", "", support,
                    "", "", "", "", state_label(active), "", "", "",
                    f"{locked_period:.9f}" if locked_period is not None else "",
                    "", "", "", probe_mode,
                ])

            if now_mono < next_analysis:
                # Session deadlines must still be enforced even between analyses.
                if (
                    active
                    and probe_mode in ("ACTIVE_CONFIRM", "ACTIVE_VALIDATE")
                    and session_deadline_mono is not None
                    and (now_mono >= session_deadline_mono or
                         (session_valid_events >= (args.active_confirm_min_events
                                                   if probe_mode == "ACTIVE_CONFIRM"
                                                   else args.validation_min_events)
                          and session_started_wall is not None
                          and now_wall - session_started_wall >= 2.0 * locked_period))
                ):
                    needed = (args.active_confirm_min_events
                              if probe_mode == "ACTIVE_CONFIRM"
                              else args.validation_min_events)
                    source = "confirm" if probe_mode == "ACTIVE_CONFIRM" else "validation"
                    if session_valid_events >= needed:
                        print(
                            f"[PROBE] {source} success valid_events={session_valid_events}/{needed}"
                        )
                        log_simple(now_wall, f"{source}_success", "pass", probe_mode, locked_period)
                        enter_sleep(now_wall, now_mono, source)
                    else:
                        print(
                            f"[PROBE] {source} failed valid_events={session_valid_events}/{needed}; "
                            "returning to full LEARNING"
                        )
                        enter_learning(now_wall, now_mono, f"{source}-failed")
                continue

            next_analysis = now_mono + args.analysis_every

            common = common_tracker.history(now_wall)
            common_times = [x[0] for x in common]

            fit: Optional[PeriodFit] = None
            if len(common_times) >= args.min_events:
                fit = estimate_period(
                    common_times,
                    min_period_s=args.period_min,
                    max_period_s=args.period_max,
                    tolerance_s=args.period_tolerance_ms / 1000.0,
                    max_multiple=args.max_multiple,
                    skip_penalty=args.skip_penalty,
                )

            if fit:
                print(
                    f"[FIT] events={len(common_times)} period={fit.period_s:.6f}s "
                    f"score={fit.score:.3f} fit={fit.fit_ratio:.3f} "
                    f"one-cycle={fit.one_cycle_ratio:.3f} "
                    f"p95-residual={fit.p95_residual_s*1000:.1f}ms"
                )
                writer.writerow([
                    now_wall, "fit", "", "", "", "", "",
                    f"{fit.period_s:.9f}", f"{fit.score:.6f}", f"{fit.fit_ratio:.6f}",
                    f"{fit.p95_residual_s*1000:.3f}", state_label(active), "", "",
                    f"{fit.period_s:.9f}",
                    f"{locked_period:.9f}" if locked_period is not None else "",
                    "", "", "fit", probe_mode,
                ])

            # Initial discovery criteria and ACTIVE maintenance criteria are intentionally separate.
            learning_fit_good = bool(
                fit
                and fit.inliers >= args.min_events
                and fit.score >= args.min_score
                and fit.fit_ratio >= args.min_fit_ratio
                and fit.p95_residual_s <= args.period_tolerance_ms / 1000.0
            )
            active_structure_good = bool(
                fit
                and fit.fit_ratio >= args.min_fit_ratio
                and fit.p95_residual_s <= args.period_tolerance_ms / 1000.0
            )
            if not active:
                if learning_fit_good and fit is not None:
                    # Repeated fits are a stability check on the learning data,
                    # not independent samples. Future-cycle confirmation supplies
                    # independent evidence before the kernel is enabled.
                    if (recent_good_period_fits and
                        abs(fit.period_s - median(list(recent_good_period_fits))) >
                            args.period_relearn_threshold_ms / 1000.0):
                        recent_good_period_fits.clear()
                    recent_good_period_fits.append(fit.period_s)
                else:
                    recent_good_period_fits.clear()

            learned_long_enough = (now_wall - learning_started_wall) >= args.learn_seconds
            reactivation_allowed = True
            if (
                last_disable_time is not None
                and last_disabled_period is not None
                and args.reactivation_cooldown_cycles > 0
            ):
                cooldown_s = args.reactivation_cooldown_cycles * last_disabled_period
                reactivation_allowed = (now_wall - last_disable_time) >= cooldown_s

            enough_lock_fits = len(recent_good_period_fits) >= args.period_lock_min_fits
            good_fit = bool(
                not active
                and learning_fit_good
                and learned_long_enough
                and reactivation_allowed
                and enough_lock_fits
            )

            if good_fit and fit is not None:
                tolerance_s = args.period_tolerance_ms / 1000.0
                # The current joint fit uses the longest current baseline;
                # repeated historical fits only demonstrate stability. Quantize
                # here so software prediction and the kernel use the same T.
                candidate_locked_period = max(0.001, round(fit.period_s * 1000.0) / 1000.0)
                lattice_anchor = choose_initial_anchor(
                    common_times, candidate_locked_period, tolerance_s
                )
                anchor = None
                if lattice_anchor is not None:
                    anchor = lattice_anchor

                if anchor is not None:
                    active = True
                    probe_mode = "ACTIVE_CONFIRM"
                    locked_period = candidate_locked_period
                    phase_anchor = anchor
                    last_valid_event = newest_phase_consistent_event(
                        common_times, anchor, candidate_locked_period, tolerance_s
                    )
                    locked_period_uncertainty = fit.period_uncertainty_s
                    locked_occupancy = fit.occupancy
                    active_since = now_wall
                    last_kernel_resync_time = now_wall
                    period_mismatch_count = 0
                    phase_error_history.clear()
                    phase_abs_error_history.clear()

                    initial_guard_ms: Optional[int] = None

                    if args.auto_prediction_guard:
                        learning_errors_ms = initial_phase_errors_ms(
                            common_times,
                            phase_anchor,
                            locked_period,
                            tolerance_s,
                            args.prediction_guard_window,
                        )

                        phase_abs_error_history.extend(
                            learning_errors_ms
                        )

                        initial_guard_ms = compute_prediction_guard_ms(
                            learning_errors_ms,
                            args.prediction_guard_safety_ms,
                            args.prediction_guard_min_ms,
                            args.prediction_guard_max_ms,
                        )

                        last_prediction_guard_ms = initial_guard_ms

                        p95_ms = (
                            percentile(learning_errors_ms, 95)
                            if learning_errors_ms
                            else 0.0
                        )

                        print(
                            f"[GUARD-INIT] "
                            f"samples={len(learning_errors_ms)} "
                            f"p95={p95_ms:.1f}ms "
                            f"guard={initial_guard_ms}ms"
                        )

                    selected_targets = choose_active_targets(
                        states,
                        targets,
                        args.bootstrap,
                        args.active_targets,
                        args.active_min_participation,
                    )
                    if len(selected_targets) >= args.min_targets:
                        current_targets = selected_targets
                    else:
                        current_targets = list(targets)
                    print(
                        f"[TARGET-PRUNE] {len(targets)} -> {len(current_targets)} targets: "
                        + ", ".join(current_targets)
                    )

                    # last_programmed remains None until independent confirmation.
                    last_programmed = None
                    session_started_wall = now_wall
                    confirm_cycles = max(args.active_confirm_cycles,
                                         math.ceil(3.0 * args.active_confirm_min_events
                                                   / max(0.2, locked_occupancy)))
                    session_deadline_mono = now_mono + confirm_cycles * locked_period
                    session_valid_slots.clear()
                    session_valid_events = 0
                    next_validation_mono = None

                    print(
                        f"[STATE] ACTIVE_CONFIRM locked_period={locked_period:.6f}s "
                        f"observed_period={fit.period_s:.6f}s anchor={phase_anchor:.6f} "
                        f"confirm_for={confirm_cycles:.1f} cycles (kernel pending confirmation)"
                    )
                    writer.writerow([
                        now_wall, "lock", "", f"{anchor:.9f}", "", "", "",
                        f"{locked_period:.9f}", f"{fit.score:.6f}", f"{fit.fit_ratio:.6f}",
                        f"{fit.p95_residual_s*1000:.3f}", "ACTIVE",
                        last_programmed[0] if last_programmed else "",
                        last_programmed[1] if last_programmed else "",
                        f"{fit.period_s:.9f}", f"{locked_period:.9f}", "", "", "lock",
                        probe_mode,
                    ])
                continue

            if active and locked_period is not None and phase_anchor is not None:
                # Detect a true period change only from structurally good fits.  Do not
                # gate this test on already being close to the locked period.
                if active_structure_good and fit is not None:
                    period_error_ms = (fit.period_s - locked_period) * 1000.0
                    if abs(period_error_ms) >= args.period_relearn_threshold_ms:
                        period_mismatch_count += 1
                        print(
                            f"[PERIOD] locked={locked_period:.6f}s observed={fit.period_s:.6f}s "
                            f"error={period_error_ms:+.1f}ms "
                            f"mismatch={period_mismatch_count}/{args.period_relearn_count}"
                        )
                    else:
                        period_mismatch_count = 0

                if period_mismatch_count >= args.period_relearn_count:
                    enter_learning(now_wall, now_mono, "period-mismatch")
                    continue

                valid = [
                    e for e in common_times
                    if phase_residual(e, phase_anchor, locked_period)
                    <= args.period_tolerance_ms / 1000.0
                    and (last_valid_event is None or e > last_valid_event + 1e-6)
                    and (session_started_wall is None or e > session_started_wall)
                ]

                if valid:
                    newest = max(valid)
                    phase_error_s, predicted_event = signed_phase_error(
                        newest, phase_anchor, locked_period
                    )
                    phase_error_ms = phase_error_s * 1000.0
                    phase_error_history.append(phase_error_s)
                    phase_abs_error_history.append(abs(phase_error_ms))
                    last_valid_event = newest
                    # Count different predicted cycles, not repeated peaks in
                    # one window or the number of analysis passes.
                    session_valid_slots.update(int(round((e - phase_anchor) / locked_period))
                                               for e in valid)
                    session_valid_events = len(session_valid_slots)

                    min_resync_interval_s = args.phase_resync_min_cycles * locked_period
                    cooldown_elapsed = (
                        last_kernel_resync_time is None
                        or now_wall - last_kernel_resync_time >= min_resync_interval_s
                    )
                    consensus_ready = len(phase_error_history) >= args.phase_consensus_min_events
                    consensus_error_s = 0.0
                    sign_ratio = 0.0
                    consensus_crossed = False

                    if consensus_ready:
                        recent_errors = list(phase_error_history)
                        consensus_error_s = statistics.median(recent_errors)
                        if consensus_error_s > 0:
                            same_sign = sum(e > 0 for e in recent_errors)
                        elif consensus_error_s < 0:
                            same_sign = sum(e < 0 for e in recent_errors)
                        else:
                            same_sign = 0
                        sign_ratio = same_sign / len(recent_errors)
                        consensus_crossed = bool(
                            abs(consensus_error_s) * 1000.0 >= args.phase_resync_threshold_ms
                            and sign_ratio >= args.phase_consensus_sign_ratio
                        )

                    action = "none"
                    if consensus_crossed and cooldown_elapsed:
                        alpha = min(1.0, max(0.0, args.phase_resync_alpha))
                        corrected_anchor = phase_anchor + consensus_error_s * alpha
                        if args.manage_enable and last_programmed is not None:
                            new_offset = program_redhat_phase_only(
                                locked_period, corrected_anchor, args.dry_run
                            )
                            if last_programmed is not None:
                                last_programmed = (last_programmed[0], new_offset)
                        phase_anchor = corrected_anchor
                        last_kernel_resync_time = now_wall
                        phase_error_history.clear()
                        action = "resync"

                    print(
                        f"[PHASE] event={newest:.6f} predicted={predicted_event:.6f} "
                        f"error={phase_error_ms:+.1f}ms action={action} "
                        f"session_events={session_valid_events}"
                    )

                    if args.auto_prediction_guard and len(phase_abs_error_history) >= 5:
                        desired_guard_ms = compute_prediction_guard_ms(
                            list(phase_abs_error_history),
                            args.prediction_guard_safety_ms,
                            args.prediction_guard_min_ms,
                            args.prediction_guard_max_ms,
                        )
                        guard_changed_enough = (
                            last_prediction_guard_ms is None
                            or abs(desired_guard_ms - last_prediction_guard_ms)
                                >= args.prediction_guard_update_step_ms
                        )
                        if guard_changed_enough:
                            print(
                                f"[GUARD] p95={percentile(list(phase_abs_error_history), 95):.1f}ms "
                                f"new_guard={desired_guard_ms}ms"
                            )
                            if args.manage_enable and last_programmed is not None:
                                sysctl_write(
                                    "net.ipv4.tcp_leo_dynamic_prediction_guard_ms",
                                    desired_guard_ms,
                                    args.dry_run,
                                )
                            last_prediction_guard_ms = desired_guard_ms

                    writer.writerow([
                        now_wall, "phase_check", "", f"{newest:.9f}", "", "", "",
                        f"{locked_period:.9f}",
                        f"{fit.score:.6f}" if fit else "",
                        f"{fit.fit_ratio:.6f}" if fit else "",
                        f"{fit.p95_residual_s*1000:.3f}" if fit else "",
                        "ACTIVE",
                        last_programmed[0] if last_programmed else "",
                        last_programmed[1] if last_programmed else "",
                        f"{fit.period_s:.9f}" if fit else "",
                        f"{locked_period:.9f}", f"{predicted_event:.9f}",
                        f"{phase_error_ms:.3f}", action, probe_mode,
                    ])

                # Initial confirmation / periodic validation is time-bounded.  On
                # success the monitor self-suspends; on failure it performs a full relearn.
                if (
                    probe_mode in ("ACTIVE_CONFIRM", "ACTIVE_VALIDATE")
                    and session_deadline_mono is not None
                    and (now_mono >= session_deadline_mono or
                         (session_valid_events >= (args.active_confirm_min_events
                                                   if probe_mode == "ACTIVE_CONFIRM"
                                                   else args.validation_min_events)
                          and session_started_wall is not None
                          and now_wall - session_started_wall >= 2.0 * locked_period))
                ):
                    needed = (args.active_confirm_min_events
                              if probe_mode == "ACTIVE_CONFIRM"
                              else args.validation_min_events)
                    source = "confirm" if probe_mode == "ACTIVE_CONFIRM" else "validation"
                    if session_valid_events >= needed:
                        print(
                            f"[PROBE] {source} success valid_events={session_valid_events}/{needed}"
                        )
                        log_simple(now_wall, f"{source}_success", "pass", probe_mode, locked_period)
                        enter_sleep(now_wall, now_mono, source)
                    else:
                        print(
                            f"[PROBE] {source} failed valid_events={session_valid_events}/{needed}; "
                            "returning to full LEARNING"
                        )
                        enter_learning(now_wall, now_mono, f"{source}-failed")
                    continue

                # During active probing sessions, if the available target count falls
                # below cross-target requirements, fail safely into full relearning.
                running_targets = {target for target, _proc in procs.values()}
                running_current = sum(1 for target in current_targets if target in running_targets)
                if running_current < args.min_targets:
                    enter_learning(now_wall, now_mono, "insufficient-probe-processes")
                    continue

    finally:
        stop_probe_processes(procs, selector)
        selector.close()
        log_file.close()
        interval_file.close()
        plot_interval_log(interval_log_path, interval_plot_path, args.interval_log_target)

    return 3 if termination_reason == "learning-timeout" else 0


if __name__ == "__main__":
    raise SystemExit(main())
