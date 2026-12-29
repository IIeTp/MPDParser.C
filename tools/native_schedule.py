"""Reproducible A/B/A timing decisions and diagnostics for the native corpus."""
from collections import Counter
from itertools import groupby
import os
from statistics import median
import subprocess

from native_corpus import CLOCK_LIMIT, RETRY_BATCHES, SAMPLES, STAGES, batch_result, measure

CONTROL_LIMIT = 3.0
TIME_LIMIT = 5.0
REQUIRED = 5
MAX_NOISY = 3


def gap(a, b):
    return 100 * abs(a - b) / a


def drift(a, b):
    return 200 * abs(a - b) / (a + b)


def change(a, b):
    return 100 * (b - a) / a


def timing_round(clocks):
    (a, x), (b, y), (c, z) = clocks
    if min(a, b, c, x, y, z) <= 0:
        raise ValueError("Invalid benchmark clocks")
    gaps = [gap(wall, cpu) for wall, cpu in clocks]
    control = drift(a, c)
    allowed = max(gaps) <= CLOCK_LIMIT and control <= CONTROL_LIMIT
    return dict(control_ns=(a + c) / 2, candidate_ns=b, control_cpu_ns=(x + z) / 2, candidate_cpu_ns=y,
                drift_pct=control, cpu_drift_pct=drift(x, z), clock_gap_pct=max(gaps),
                change_pct=change((a + c) / 2, b), cpu_change_pct=change((x + z) / 2, y),
                accepted=int(allowed), **{s + "_gap_pct": g for s, g in zip(STAGES, gaps, strict=True)})


def evaluate(rounds):
    eligible = [r for r in rounds if r["accepted"]]
    if len(eligible) != REQUIRED:
        if len(eligible) > REQUIRED:
            raise ValueError("Too many accepted rounds")
        return ("control_drift" if sum(r["drift_pct"] <= CONTROL_LIMIT for r in rounds) < REQUIRED
                else "clock_gap"), {}
    return summarize_eligible(eligible)


def summarize_eligible(eligible):
    metrics = {}
    for key in ("control_ns", "candidate_ns", "control_cpu_ns", "candidate_cpu_ns", "change_pct", "cpu_change_pct"):
        metrics[key] = median(r[key] for r in eligible)
    for key in ("control", "candidate"):
        mid = metrics[key + "_ns"]
        metrics[key + "_mad_pct"] = median(gap(mid, r[key + "_ns"]) for r in eligible)
    metrics["median_gap_pp"] = abs(change(metrics["control_ns"], metrics["candidate_ns"]) - metrics["change_pct"])
    if metrics["control_mad_pct"] > CONTROL_LIMIT:
        return "unstable_controls", metrics
    if metrics["median_gap_pp"] > CONTROL_LIMIT:
        return "inconsistent_medians", metrics
    if metrics["candidate_mad_pct"] > CONTROL_LIMIT:
        return "unstable_candidate", metrics
    return ("slow" if metrics["change_pct"] > TIME_LIMIT else "pass"), metrics


def check_window(rounds):
    """Use the first five eligible triplets and check any excess as a second stability condition."""
    eligible = [r for r in rounds if r["accepted"]]
    vote, metrics = evaluate(eligible[:REQUIRED] if len(eligible) > REQUIRED else rounds)
    guard, report = "", {}
    if len(eligible) > REQUIRED:
        guard, report = summarize_eligible(eligible)
        # Extra samples may veto a pass. They cannot clear a slowdown or noisy series.
        if vote == "pass" and guard != "pass":
            vote = "window_" + guard
    details = dict(window_decision=guard, window_change_pct=report.get("change_pct", ""),
                   window_control_mad_pct=report.get("control_mad_pct", ""),
                   window_candidate_mad_pct=report.get("candidate_mad_pct", ""),
                   window_gap_pp=report.get("median_gap_pp", ""))
    return vote, metrics, details


def verdict(votes):
    slow = sum(v["change_pct"] > TIME_LIMIT for v in votes)
    if slow >= 2:
        return "slowdown"
    if votes and (not slow or len(votes) - slow >= 2):
        return "pass"
    return "inconclusive"


def quality(rounds):
    paths = Counter()
    for r in rounds:
        paths[r["drift_pct"] > CONTROL_LIMIT, r["clock_gap_pct"] > CLOCK_LIMIT] += 1
    if paths[False, False] != sum(r["accepted"] for r in rounds):
        raise ValueError("Inconsistent timing filters")
    return dict(eligible=paths[False, False], drift_only=paths[True, False], clock_only=paths[False, True],
                both=paths[True, True], cpu_drift=sum(r["cpu_drift_pct"] > CONTROL_LIMIT for r in rounds),
                shared_drift=sum(min(r["cpu_drift_pct"], r["drift_pct"]) > CONTROL_LIMIT for r in rounds),
                **{s + "_gaps": sum(r[s + "_gap_pct"] > CLOCK_LIMIT for r in rounds) for s in STAGES})


class SeriesVotes:
    """Keep earlier votes when a preselected schedule calls for extra evidence after noisy series."""
    def __init__(self, confirm_noisy):
        self.confirm_noisy = confirm_noisy
        self.votes = []
        self.noisy = self.extra = 0
        self.confirmed = set()
        self.status = "inconclusive"

    @property
    def pending(self):
        return self.status == "inconclusive" and (self.noisy < MAX_NOISY or
                                                  (self.confirm_noisy and self.extra < 6))

    def add(self, decision, metrics, cpu):
        if not self.pending:
            raise ValueError("Unexpected series after timing decision")
        if self.noisy >= MAX_NOISY:
            if not isinstance(cpu, int) or cpu < 0:
                raise ValueError("Missing confirmation CPU")
            self.extra += 1
            if decision == "pass":
                self.confirmed.add(cpu)
        if decision in ("pass", "slow"):
            if (decision == "slow") != (metrics["change_pct"] > TIME_LIMIT):
                raise ValueError("Inconsistent slowdown vote")
            self.votes.append(metrics)
        else:
            self.noisy += 1
        self.status = verdict(self.votes)
        if self.status == "pass" and self.extra and len(self.confirmed) < 2:
            self.status = "inconclusive"
        return self.status


def window_size(needed, available, spread, width):
    return min(width if width else needed, available) if spread else min(needed, available, 1)


def window_audit(rounds, attempts, spread, first_width=0):
    """Reconstruct which independent triplets ran together, including discarded controls."""
    ids, groups = [], []
    needed = REQUIRED
    while needed > 0 and len(ids) < attempts:
        width = window_size(needed, attempts - len(ids), spread, first_width if not ids else 0)
        batch = rounds[len(ids):len(ids) + width]
        if len(batch) != width:
            raise ValueError("Incomplete measurement window")
        groups.append([r for r in batch if r["accepted"]])
        ids.extend([len(groups)] * width)
        needed -= len(groups[-1])
    if not groups or len(ids) != len(rounds):
        raise ValueError("Unexpected number of timing rounds")

    def span(field):
        medians = [median(r[field] for r in group) for group in groups if group]
        return drift(min(medians), max(medians)) if medians else ""

    return ids, dict(windows=len(groups), eligible_windows=sum(bool(g) for g in groups),
                     first_eligible=len(groups[0]), control_span_pct=span("control_ns"),
                     control_cpu_span_pct=span("control_cpu_ns"))


def worker_order(workers, sample):
    """Rotate entire A/B/A triplets between batches to vary their positions in the series."""
    if workers < len(STAGES) or workers % len(STAGES):
        raise ValueError("Incomplete worker triplet")
    start = sample * len(STAGES)
    for i in range(workers):
        yield (start + i) % workers


def interleaved(runner, libraries, entry, boundary, storage, workload, longer, batch_count=SAMPLES, rotate=False):
    """Keep separate processes, workspaces and calibration for all three stages."""
    jobs = []
    batches = [[] for _ in libraries]
    action = "interleave-long" if longer else "interleave"
    try:
        for lib in libraries:
            p = subprocess.Popen([runner, lib, "--bench", action, boundary, storage, *entry],
                                 stdout=subprocess.PIPE, stdin=subprocess.PIPE, text=True)
            jobs.append(p)
            if p.stdout.readline() != "ready\n":
                raise ValueError(f"{entry[0]}: missing calibration signal")
        for sample in range(batch_count):
            for idx in worker_order(len(jobs), sample if rotate else 0):
                p, rows = jobs[idx], batches[idx]
                p.stdin.write("x")
                p.stdin.flush()
                line = p.stdout.readline()
                if not line:
                    raise ValueError(f"{entry[0]}: incomplete interleaved batch")
                rows.append(line.rstrip("\n").split("\t"))
        for p in jobs:
            if p.stdout.read() or p.wait() != 0:
                raise ValueError(f"{entry[0]}: invalid batch termination")
    finally:
        for p in jobs:
            if p.poll() is None:
                p.kill()
            p.wait()
            p.stdin.close()
            p.stdout.close()
    return [batch_result(data, entry[0], workload, False, batch_count) for data in batches]


def series(runner, libs, entry, boundary, storage, workload, attempts, longer, interleave=False, spread=False,
           batch_count=SAMPLES, rotate=False, first_width=0):
    rounds, raw = [], []
    libraries = (libs[0], libs[1], libs[0])
    needed = REQUIRED
    while needed > 0 and len(rounds) < attempts:
        # Spread independent rounds over the same time interval. No worker
        # supplies two rounds and no collected round is discarded on success.
        width = window_size(needed, attempts - len(rounds), spread, first_width if not rounds else 0)
        if interleave or spread:
            measurements = interleaved(runner, libraries * width, entry, boundary, storage, workload, longer,
                                       batch_count, rotate)
        else:
            measurements = [measure(runner, lib, entry, "long" if longer else "time", boundary, storage, workload, batch_count)
                            for lib in libraries]
        for offset in range(0, width * len(STAGES), len(STAGES)):
            trial, clocks = len(rounds) + 1, []
            group = measurements[offset:offset + len(STAGES)]
            for label, (wall, cpu, batches, _) in zip(STAGES, group, strict=True):
                raw.extend((trial, label, n, *row) for n, row in enumerate(batches, 1))
                clocks.append((wall, cpu))
            rounds.append(timing_round(clocks))
            needed -= rounds[-1]["accepted"]
    return rounds, raw, next(iter(os.sched_getaffinity(0)))


def cpu_spread(vote, batches):
    """Separate variation within a process from variation between the primary vote's round medians."""
    report = {}
    for role in ("control", "candidate"):
        samples = batches[role]
        clocks = [r[role + "_cpu_ns"] for r in vote]
        if len(vote) == REQUIRED:
            mid = median(clocks)
            report[role + "_cpu_mad_pct"] = median(gap(mid, t) for t in clocks)
            report[role + "_batch_cpu_mad_pct"] = median(mad for mad, _ in samples)
            report[role + "_batch_cpu_gap_pct"] = median(shift for _, shift in samples)
        else:
            report[role + "_cpu_mad_pct"] = ""
            report[role + "_batch_cpu_mad_pct"] = ""
            report[role + "_batch_cpu_gap_pct"] = ""
    return report


def batch_trends(raw, rounds, windows, batch_count):
    """Compare CPU times at matching batch positions in each interleaved window after replay."""
    width = batch_count * len(STAGES)
    if (batch_count not in RETRY_BATCHES or len(rounds) != len(windows) or not rounds
            or len(raw) != len(rounds) * width):
        raise ValueError("Incomplete batch window")
    offset = 0
    half = batch_count // 2
    for expected, (window, group) in enumerate(groupby(windows), 1):
        if window != expected:
            raise ValueError("Nonconsecutive batch windows")
        count = sum(1 for _ in group)
        controls, candidates = [], []
        for i in range(offset, offset + count):
            for j, stage in enumerate(STAGES):
                start = i * width + j * batch_count
                samples = [r[5] / r[3] for r in raw[start:start + batch_count]]
                (candidates if stage == "after" else controls).append(samples)
        baseline = list(map(median, zip(*controls, strict=True)))
        candidate = list(map(median, zip(*candidates, strict=True)))
        ratio = [b / a for a, b in zip(baseline, candidate, strict=True)]
        result = dict(window=window, rounds=count, eligible=sum(r["accepted"] for r in rounds[offset:offset+count]))
        for name, values in (("control", baseline), ("candidate", candidate), ("ratio", ratio)):
            early, late = median(values[:half]), median(values[-half:])
            if name != "ratio":
                result[name + "_early_ns"] = early
                result[name + "_late_ns"] = late
            result[name + "_shift_pct"] = change(early, late)
            center = median(values)
            result[name + "_mad_pct"] = median(gap(center, v) for v in values)
        yield result
        offset += count


def replay(raw, rounds, batch_count=SAMPLES):
    """Check all three medians from the individual elapsed and CPU times before voting."""
    if batch_count not in RETRY_BATCHES or len(raw) != len(rounds) * len(STAGES) * batch_count:
        raise ValueError("Missing or repeated timing samples")
    stream = iter(raw)
    vote, batches = [], {"control": [], "candidate": []}
    for trial, expected in enumerate(rounds, 1):
        clocks = []
        primary = expected["accepted"] and len(vote) < REQUIRED
        for stage in STAGES:
            rows = [next(stream) for _ in range(batch_count)]
            if (any(r[:3] != (trial, stage, n) or min(r[3:]) <= 0 for n, r in enumerate(rows, 1))
                    or len({r[3] for r in rows}) != 1):
                raise ValueError("Inconsistent sample order or batch length")
            clocks.append(tuple(median(r[i] for r in rows) / rows[0][3] for i in (4, 5)))
            if primary:
                # All batches in a process used the same iteration count. Exclude the central batch
                # from both halves so the early and late medians cover disjoint samples.
                cpu = [r[5] / r[3] for r in rows]
                mid, half = clocks[-1][1], batch_count // 2
                mad = median(gap(mid, value) for value in cpu)
                shift = gap(median(cpu[:half]), median(cpu[-half:]))
                batches["candidate" if stage == "after" else "control"].append((mad, shift))
        if timing_round(clocks) != expected:
            raise ValueError("Decision differs from captured clock pairs")
        if primary:
            vote.append(expected)
    return cpu_spread(vote, batches)
