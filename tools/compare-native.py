#!/usr/bin/env python3
"""Compare Release libraries on the entire manifest list, with optional independent speed targets."""
import argparse
from collections import Counter, defaultdict
from concurrent.futures import ThreadPoolExecutor
import csv
import filecmp
from itertools import count, cycle
import json
from math import isfinite
import os
from pathlib import Path
import shutil
from statistics import median
import sys

from native_corpus import (CORE_COLUMNS, CPU_COLUMNS, RETRY_BATCHES, SAMPLES, build_runner, capture_library,
                           core_delta, core_ticks, coverage_options, cpu_delta, cpu_stat, cpu_stat_path, digest,
                           inputs, measure_memory, read, save, verify, verify_inputs)
from native_schedule import (CONTROL_LIMIT, REQUIRED, SeriesVotes, change, check_window, drift, quality,
                             batch_trends, replay, series, window_audit)

COMMON = ("fixtures", "coverage", "urls", "boundary", "memory_only", "batch_ms", "retry_batches",
          "interleave", "spread_rounds", "rotate_rounds", "retry_window", "rotation_cpus", "jobs", "max_attempts",
          "confirm_noisy")


def overall(statuses):
    priority = ("failed", "memory_growth", "slowdown", "no_speedup", "inconclusive", "pass")
    if not statuses or not set(statuses) <= set(priority):
        raise ValueError("Missing or incomplete comparison")
    return next(s for s in priority if s in statuses)


def targets(paths, rows):
    groups = {}
    for i, path in enumerate(paths, 1):
        names = path.read_text(encoding="utf-8-sig").splitlines()
        if not names or len(set(names)) != len(names) or not set(names) <= rows.keys():
            raise ValueError(f"{path}: empty, repeated or unknown target")
        groups["target" if i == 1 else f"target_{i}"] = set(names)
    return groups


def speed_targets(args, rows):
    """Hash and report every group in both modes. Only the requested modes must improve."""
    groups, files, required = {}, {}, []
    for mode, paths in (("both", args.require_faster_on), ("ordinary", args.require_ordinary_faster_on),
                        ("packed", args.require_packed_faster_on)):
        for (label, names), path in zip(targets(paths, rows).items(), paths, strict=True):
            key = label if mode == "both" else f"{mode}_{label}"
            groups[key], files[key] = names, path
            if mode in ("both", args.storage):
                required.append(key)
    if args.require_faster:
        groups["all"] = set(rows)
        required.append("all")
    return groups, files, required


def compare_memory(out, rows, left, right, checks):
    fields = ("source", "workspace", "peak", "source_peak", "workspace_peak", "rss", "growth_calls")
    verification = ("peak_tracked_heap_bytes", "peak_source_buffer_bytes", "peak_other_tracked_heap_bytes")
    records, growth = [], {}
    for name in rows:
        a, b = left[name], right[name]
        if a["workload"] != b["workload"]:
            raise ValueError(f"{name}: compared different workloads")
        increased = [f for f in fields[:-2] if b[f] > a[f]]
        increased.extend("verify_" + key for key in verification if int(checks[1][name][key]) > int(checks[0][name][key]))
        if increased:
            growth[name] = increased
        records.append((name, a["workload"], a["peak_phase"], b["peak_phase"],
                        *(value for f in fields for value in (a[f], b[f], b[f] - a[f])), " ".join(increased)))
    columns = " ".join(prefix + f for f in fields for prefix in ("baseline_", "candidate_", "delta_"))
    save(out / "memory.csv", "fixture workload baseline_phase candidate_phase " + columns + " growth", records)
    return growth


def pool_size(limit):
    cores = sorted(os.sched_getaffinity(0))
    budget = len(cores)
    try:
        cap, period = Path("/sys/fs/cgroup/cpu.max").read_text().split()
        if cap != "max":
            budget = max(1, int(cap) // int(period))
    except OSError:
        pass
    return cores[:min(budget, limit)]


def compare_time(args, out, runner, rows, workloads, libraries):
    states = {name: SeriesVotes(args.confirm_noisy) for name in rows}
    attempts = Counter()
    cpus = pool_size(args.jobs)
    quota = cpu_stat_path()
    pending = list(rows)
    trends = []
    with ((out / "batches.csv").open("w", newline="") as samples,
          (out / "paired.csv").open("w", newline="") as pairs,
          (out / "series.csv").open("w", newline="") as audit):
        raw, paired, series_log = csv.writer(samples), csv.writer(pairs), csv.writer(audit)
        raw.writerow("fixture series round stage sample iterations elapsed_ns thread_ns".split())
        stats = "control_ns candidate_ns control_cpu_ns candidate_cpu_ns change_pct cpu_change_pct control_mad_pct candidate_mad_pct median_gap_pp".split()
        first = True
        for index in count(1):
            # Repeat noisy or potentially slow cases serially on one of the original cores.
            # Move only between complete series. Controls and candidate always share one CPU.
            if args.rotation_cpus:
                target = args.rotation_cpus[(index - 1) % len(args.rotation_cpus)]
                pin = cycle([target])
            else:
                pin = cycle(cpus)
            lengths = {n: args.retry_batches if states[n].noisy else SAMPLES for n in pending}
            widths = {n: args.retry_window if states[n].noisy else 0 for n in pending}
            def run(name):
                affinity = os.sched_getaffinity(0)
                core = next(iter(affinity)) if len(affinity) == 1 else ""
                ticks = core_ticks(core)
                before = cpu_stat(quota)
                result = series(runner, libraries, rows[name][0], args.boundary,
                                args.storage, workloads[name]["workload"], args.attempts, states[name].noisy > 0,
                                args.interleave, args.spread_rounds, lengths[name], args.rotate_rounds, widths[name])
                quota_change = cpu_delta(before, cpu_stat(quota))
                final = core_ticks(core) if result[-1] == core else None
                return result, (*quota_change, *core_delta(ticks, final))

            def bind():
                os.sched_setaffinity(0, {next(pin)})

            with ThreadPoolExecutor(max_workers=len(cpus) if index == 1 else 1, initializer=bind) as pool:
                for name, result in zip(pending, pool.map(run, pending), strict=True):
                    (rounds, batch, cpu), pressure = result
                    if args.rotation_cpus and cpu != target:
                        raise ValueError(f"{name}: timing worker moved from CPU {target} to {cpu}")
                    spread = replay(batch, rounds, lengths[name])
                    decision, metrics, check = check_window(rounds)
                    flags = quality(rounds)
                    windows, shifts = window_audit(rounds, args.attempts, args.spread_rounds, widths[name])
                    if args.interleave:
                        for item in batch_trends(batch, rounds, windows, lengths[name]):
                            trends.append(dict(fixture=name, series=index, cpu=cpu, batches=lengths[name], **item))
                    flags.update(shifts)
                    flags.update(check)
                    flags.update(spread)
                    if first:
                        paired.writerow(("fixture", "series", "round", "window", *rounds[0]))
                        series_log.writerow(("fixture", "series", "cpu", "target_ms", "batches", "attempts", "decision",
                                             "verdict_after_series", "confirmation", *flags, *stats, *CPU_COLUMNS, *CORE_COLUMNS))
                        first = False
                    attempts[name] += len(rounds)
                    state = states[name]
                    target_ms = args.batch_ms * (3 if state.noisy else 1)
                    state.add(decision, metrics, cpu)
                    raw.writerows((name, index, *r) for r in batch)
                    paired.writerows((name, index, i, windows[i - 1], *r.values()) for i, r in enumerate(rounds, 1))
                    series_log.writerow((name, index, cpu, target_ms, lengths[name], len(rounds), decision, state.status, state.extra,
                                         *flags.values(), *(metrics.get(f, "") for f in stats), *pressure))
                    for file in (samples, pairs, audit):
                        file.flush()
            pending = [n for n in pending if states[n].pending]
            print(f"Series {index} complete, {len(pending)} fixtures awaiting another series", flush=True)
            if not pending:
                break
    if trends:
        save(out / "batch-windows.csv", " ".join(trends[0]), (r.values() for r in trends))
    times = {}
    for name, state in states.items():
        valid = state.votes
        results = {f: median(v[f] for v in valid) if valid else "" for f in stats[:6]}
        times[name] = dict(status=state.status, attempts=attempts[name], accepted=len(valid) * REQUIRED, **results)
    save(out / "comparison.csv", "fixture status attempts accepted " + " ".join(stats[:6]),
         ((name, *r.values()) for name, r in times.items()))
    return times


def summarize(groups, times, memory):
    result = {}
    for label, names in groups.items():
        group = [times[n] for n in sorted(names) if times[n]["status"] != "inconclusive"] if times else []
        r = result[label] = {"fixtures": len(names)}
        for tag, values in memory.items():
            r[tag] = {field: max(values[name][field] for name in names) for field in ("peak", "workspace", "rss")}
        if times:
            r["conclusive"] = len(group)
        if group:
            for suffix in ("ns", "cpu_ns"):
                a, b = (sum(x[key + suffix] for x in group) for key in ("control_", "candidate_"))
                prefix = "cpu_" if suffix == "cpu_ns" else ""
                r.update({prefix + "baseline_ms": a / 1e6, prefix + "candidate_ms": b / 1e6,
                          prefix + "change_pct": change(a, b)})
    return result


def decide(groups, required, problems, growth):
    if growth:
        return "memory_growth"
    if problems:
        return "slowdown" if "slowdown" in problems.values() else "inconclusive"
    if any(groups[k]["change_pct"] >= 0 for k in required):
        return "no_speedup"
    return "pass"


CLOCKS = ("control_ns", "candidate_ns", "control_cpu_ns", "candidate_cpu_ns")
METRICS = (*CLOCKS, "change_pct", "cpu_change_pct")
RANGES = ("estimates", "control_shift", *(field.removesuffix("_ns") + "_" + suffix
          for field in CLOCKS for suffix in ("min_ns", "max_ns", "span_pct")))


def series_ranges(name, rows, timing, confirm_noisy=False):
    """Reconstruct the votes and expose differences between separate measurement series."""
    estimates, state = [], SeriesVotes(confirm_noisy)
    for r in rows:
        point = {}
        valid = r["decision"] in ("pass", "slow")
        if valid or any(r[k] for k in METRICS):
            point = {k: float(r[k]) for k in METRICS}
            if not all(map(isfinite, point.values())) or any(point[k] <= 0 for k in CLOCKS):
                raise ValueError(f"{name}: invalid series clocks")
            estimates.append(point)
        state.add(r["decision"], point, int(r["cpu"]) if confirm_noisy else None)
        if state.status != r["verdict_after_series"] or state.extra != int(r.get("confirmation", 0)):
            raise ValueError(f"{name}: inconsistent series verdict")
    if confirm_noisy and state.pending:
        raise ValueError(f"{name}: incomplete timing schedule")
    votes = state.votes
    for field in METRICS:
        actual = float(timing[field]) if timing[field] else None
        expected = median(v[field] for v in votes) if votes else None
        if expected != actual:
            raise ValueError(f"{name}: inconsistent comparison median for {field}")

    def ranges(points):
        result = dict.fromkeys(RANGES, "")
        result["estimates"] = len(points)
        if len(points) < 2:
            return result
        for field in CLOCKS:
            prefix = field.removesuffix("_ns")
            values = [v[field] for v in points]
            lo, hi = min(values), max(values)
            result[prefix + "_min_ns"] = lo
            result[prefix + "_max_ns"] = hi
            result[prefix + "_span_pct"] = drift(lo, hi)
        result["control_shift"] = int(max(result["control_span_pct"], result["control_cpu_span_pct"]) > CONTROL_LIMIT)
        return result

    return ranges(votes), ranges(estimates)


def manifest_report(out, storage, names, memory_only, confirm_noisy=False):
    """Keep timing, memory and coverage visible together, even when both checks fail."""
    def indexed(filename):
        source = read(out / filename)
        table = {r["fixture"]: r for r in source}
        if len(table) != len(source) or table.keys() != set(names):
            raise ValueError(f"{filename}: missing, duplicate or unexpected manifest")
        return table

    memory = indexed("memory.csv")
    timings = {} if memory_only else indexed("comparison.csv")
    grouped, last, spans = defaultdict(list), {}, {}
    ranges = []
    if timings:
        for r in read(out / "series.csv"):
            n = r["fixture"]
            grouped[n].append(r)
            if n not in timings or int(r["series"]) != len(grouped[n]):
                raise ValueError(f"{n}: inconsistent timing series")
            last[n] = r["verdict_after_series"]
        if last != {n: r["status"] for n, r in timings.items()}:
            raise ValueError("Timing verdicts differ between series and comparison reports")
        for n, items in grouped.items():
            votes, estimates = series_ranges(n, items, timings[n], confirm_noisy)
            count = votes["estimates"]
            spans[n] = (len(items) - 1, len(items) - count, count, votes["control_shift"],
                        votes["control_span_pct"], votes["control_cpu_span_pct"])
            if len(items) > 1:
                for scope, values in (("voting", votes), ("estimated", estimates)):
                    ranges.append((n, storage, timings[n]["status"], len(items), scope, *(values[k] for k in RANGES)))
        save(out / "series-ranges.csv", "fixture storage timing series scope " + " ".join(RANGES), ranges)
    sizes = "baseline_peak candidate_peak baseline_workspace candidate_workspace baseline_rss candidate_rss"
    clocks = "control_ns candidate_ns change_pct control_cpu_ns candidate_cpu_ns cpu_change_pct"
    columns = ("fixture storage status workload timing retries noisy_series voting_series baseline_shift "
               "baseline_span_pct baseline_cpu_span_pct " + clocks.replace("control_", "baseline_") + " " + sizes + " growth")
    data = []
    seen = set()
    for r in read(out / "manifest-coverage.csv"):
        n = r["fixture"]
        if n in seen or r["status"] != ("matched" if n in memory else "unselected"):
            raise ValueError(f"{n}: inconsistent manifest coverage")
        seen.add(n)
        if n not in memory:
            data.append((n, storage, "unselected", *([""] * (len(columns.split()) - 3))))
            continue
        m, t = memory[n], timings.get(n, {})
        status = "memory_growth" if m["growth"] else t.get("status", "pass")
        data.append((n, storage, status, m["workload"], t.get("status", "not_measured"),
                     *spans.get(n, ("",) * 6), *(t.get(k, "") for k in clocks.split()),
                     *(m[k] for k in sizes.split()), m["growth"]))
    if memory.keys() - seen:
        raise ValueError("Missing coverage for measured inputs")
    save(out / "manifests.csv", columns, data)


class Benchmark:
    """Keep the original executable for all modes and revisions of one report."""
    def __init__(self):
        self.source = None

    def install(self, runner, cc, batch_ms, retry_batches):
        settings = (cc, batch_ms, retry_batches)
        if self.source is None:
            build_runner(runner, cc, batch_ms, retry_batches=retry_batches)
            self.settings = settings
            self.sha256 = digest(runner)
            self.source = runner
        else:
            if settings != self.settings:
                raise ValueError("Benchmark build settings changed between comparisons")
            shutil.copy(self.source, runner)
            if digest(runner) != self.sha256:
                raise ValueError("Benchmark executable changed between comparisons")


def identical_inputs(out, rows, memory, times):
    """Audit the independent observations of identical input and history bytes."""
    groups = defaultdict(list)
    for name, (_, hashes, _) in rows.items():
        groups[Path(name).suffix, hashes].append(name)

    fields = ("control_ns", "candidate_ns", "control_cpu_ns", "candidate_cpu_ns")
    statuses, report = Counter(), []
    for (_, hashes), names in groups.items():
        if len(names) == 1:
            continue
        anchor = names[0]
        for name in names[1:]:
            if rows[name][2] != rows[anchor][2]:
                raise ValueError(f"{name}: expected result differs from identical input {anchor}")
            for label, measurements in memory.items():
                a, b = measurements[anchor], measurements[name]
                changed = sorted(k for k in (a.keys() | b.keys()) - {"rss"} if a.get(k) != b.get(k))
                if changed:
                    raise ValueError(f"{name}: {label} differs from identical input {anchor} in {', '.join(changed)}")

        status = "not_measured"
        spans = [""] * len(fields)
        if times:
            decisions = {times[n]["status"] for n in names}
            if not decisions <= {"pass", "slowdown", "inconclusive"}:
                raise ValueError(f"{anchor}: unexpected timing verdict")
            status = "inconclusive"
            if "inconclusive" not in decisions:
                spans = []
                for field in fields:
                    values = [float(times[n][field]) for n in names]
                    if not all(isfinite(x) and x > 0 for x in values):
                        raise ValueError(f"{anchor}: invalid time in {field}")
                    spans.append(drift(min(values), max(values)))
                status = "shifted" if max(spans) > CONTROL_LIMIT else "stable"
                if len(decisions) != 1:
                    status = "disagreement"
        statuses[status] += 1
        for name in names:
            timing = times.get(name, {})
            measured = timing.get("status") in ("pass", "slowdown")
            history = hashes[1] if len(hashes) == 2 else ""
            report.append((name, anchor, len(names), hashes[0], history, status, memory["baseline"][name]["workload"],
                           timing.get("status", ""), timing["change_pct"] if measured else "",
                           timing["cpu_change_pct"] if measured else "", *spans))
    save(out / "identical-inputs.csv", "fixture anchor fixtures input_sha256 history_sha256 status workload "
         "timing change_pct cpu_change_pct control_span_pct candidate_span_pct control_cpu_span_pct "
         "candidate_cpu_span_pct", report)
    return statuses


def compare(args):
    out = args.output.resolve()
    rows, coverage = inputs(args.fixtures, out, args.require_full_corpus)
    selected, lists, required = speed_targets(args, rows)
    runner = out / "bench"
    args.benchmark.install(runner, args.cc, args.batch_ms, args.retry_batches)
    files = {"fixtures": args.fixtures, "runner": runner, **lists}
    hashes = {p: digest(p) for p in files.values()}
    for label, source, tag in (("baseline", args.baseline, "a"), ("candidate", args.candidate, "b")):
        files[label], expected = capture_library(source, out, tag)
        if hashes.setdefault(source, expected) != expected:
            raise ValueError(f"{source}: changed between baseline and candidate snapshots")
        hashes[files[label]] = expected
    memory, checks, urls = {}, [], {}
    for label in ("baseline", "candidate"):
        dest = out / label
        urls[label] = verify(runner, files[label], args.fixtures, rows, dest)
        checks.append({r["fixture"]: r for r in read(dest / "verify-memory.csv")})
        memory[label] = measure_memory(runner, files[label], rows, dest, args.storage)
    for artifact in ("content.csv", "urls.bin", "hls-urls.csv"):
        if not filecmp.cmp(out / "baseline" / artifact, out / "candidate" / artifact, shallow=False):
            raise ValueError(f"Native results differ in {artifact}")
    growth = compare_memory(out, rows, memory["baseline"], memory["candidate"], checks)
    print(f"Verified output and isolated memory for {len(rows)} manifests, {len(growth)} increases", flush=True)
    libraries = files["baseline"], files["candidate"]
    times = {} if args.memory_only else compare_time(args, out, runner, rows, memory["baseline"], libraries)
    problems = {n: r["status"] for n, r in times.items() if r["status"] != "pass"}
    groups = {"all": set(rows), **selected}
    for name, info in memory["baseline"].items():
        groups.setdefault(info["workload"], set()).add(name)
        groups.setdefault("DASH" if name.endswith(".mpd") else "HLS", set()).add(name)
    results = summarize(groups, times, memory)
    status = decide(results, required, problems, growth)
    verify_inputs(rows, hashes)
    manifest_report(out, args.storage, rows, args.memory_only, args.confirm_noisy)
    repeated = identical_inputs(out, rows, memory, times)
    return dict(status=status, fixtures=len(rows), coverage=coverage, urls=urls["candidate"],
                boundary=args.boundary, storage=args.storage, memory_only=args.memory_only, interleave=args.interleave,
                batch_ms=args.batch_ms, retry_batches=args.retry_batches, jobs=args.jobs, max_attempts=args.attempts,
                spread_rounds=args.spread_rounds, rotate_rounds=args.rotate_rounds, retry_window=args.retry_window,
                rotation_cpus=args.rotation_cpus, confirm_noisy=args.confirm_noisy,
                sha256={k: hashes[v] for k, v in files.items()}, problems=problems, memory_growth=growth,
                groups=results, targets={k: sorted(v) for k, v in selected.items()},
                required_speedups=required, identical_inputs=repeated)


def storage_modes(out, coverage, memory_only):
    """Compare separately measured workloads within each build. These differences never enter a vote."""
    modes = ("ordinary", "packed")
    columns = ("fixture build workload ordinary_workload packed_workload ordinary_timing packed_timing "
               "ordinary_peak packed_peak delta_peak ordinary_workspace packed_workspace delta_workspace "
               "ordinary_rss packed_rss delta_rss ordinary_ns packed_ns change_pct "
               "ordinary_cpu_ns packed_cpu_ns cpu_change_pct")
    tables = [read(out / mode / "manifests.csv") for mode in modes]
    seen, records = set(), []
    skipped = 0
    for pair in zip(*tables, strict=True):
        a, b = pair
        name = a["fixture"]
        missing = a["status"] == "unselected"
        if (not name or name in seen or name != b["fixture"] or missing != (b["status"] == "unselected")
                or (a["storage"], b["storage"]) != modes):
            raise ValueError(f"{name}: mismatched storage reports")
        seen.add(name)
        skipped += missing
        for build in ("baseline", "candidate"):
            if missing:
                records.append((name, build, "unselected", *([""] * (len(columns.split()) - 3))))
                continue
            workloads = a["workload"], b["workload"]
            times = a["timing"], b["timing"]
            allowed = {"not_measured"} if memory_only else {"pass", "slowdown", "inconclusive"}
            if not all(workloads) or not set(times) <= allowed:
                raise ValueError(f"{name}: incomplete storage measurements")
            values = [name, build, "same" if workloads[0] == workloads[1] else "different", *workloads, *times]
            for field in ("peak", "workspace", "rss"):
                left, right = (int(r[f"{build}_{field}"]) for r in pair)
                if min(left, right) < 0:
                    raise ValueError(f"{name}: invalid storage size")
                values.extend((left, right, right - left))
            for field in ("ns", "cpu_ns"):
                if memory_only or "inconclusive" in times:
                    values.extend(("", "", ""))
                    continue
                left, right = (float(r[f"{build}_{field}"]) for r in pair)
                if not all(isfinite(x) and x > 0 for x in (left, right)):
                    raise ValueError(f"{name}: invalid storage clock")
                values.extend((left, right, change(left, right)))
            records.append(values)
    if skipped != coverage.get("unselected", 0) or len(seen) - skipped != coverage["matched"]:
        raise ValueError("Incomplete storage coverage")
    save(out / "storage-modes.csv", columns, records)


def compare_both(args):
    """Run both checks even if one fails, then reject differences in inputs or outputs."""
    modes = {}
    coverage_hashes = set()
    for mode in ("ordinary", "packed"):
        config = argparse.Namespace(**{**vars(args), "storage": mode, "output": args.output / mode})
        report = run_report(config)
        modes[mode] = report
        if report["status"] != "failed":
            coverage_hashes.add(digest(config.output / "manifest-coverage.csv"))
    statuses = {mode: r["status"] for mode, r in modes.items()}
    if "failed" in statuses.values():
        return dict(status="failed", storage="both", modes=statuses,
                    errors={k: r["error"] for k, r in modes.items() if r["status"] == "failed"})
    left, right = modes.values()
    common = (*COMMON, "sha256", "targets")
    changed = [k for k in (*COMMON, "targets") if left[k] != right[k]]
    for k in sorted(left["sha256"].keys() | right["sha256"].keys()):
        if k not in left["sha256"] or k not in right["sha256"] or left["sha256"][k] != right["sha256"][k]:
            changed.append(f"sha256.{k}")
    if len(coverage_hashes) != 1:
        changed.append("manifest-coverage.csv")
    if changed:
        raise ValueError(f"{', '.join(changed)} changed between storage modes")
    status = overall(statuses.values())
    storage_modes(args.output, left["coverage"], left["memory_only"])
    return dict(status=status, storage="both", modes=statuses, **{k: left[k] for k in common},
                required_speedups={k: v["required_speedups"] for k, v in modes.items()},
                groups={k: v["groups"] for k, v in modes.items()},
                problems={k: v["problems"] for k, v in modes.items()},
                memory_growth={k: v["memory_growth"] for k, v in modes.items()})


def voting_cpus(root, timings):
    """Track discarded series separately from the votes used for each median."""
    history = defaultdict(list)
    for r in read(root / "series.csv"):
        name = r["fixture"]
        rows = history[name]
        if name not in timings or int(r["series"]) != len(rows) + 1 or int(r["cpu"]) < 0:
            raise ValueError(f"{name}: invalid series order or CPU")
        rows.append(r)
    result, per_cpu = {}, {}
    for name, timing in timings.items():
        rows = history[name]
        grouped = defaultdict(list)
        discarded = Counter()
        votes = []
        for r in rows:
            cpu = int(r["cpu"])
            if r["decision"] in ("pass", "slow"):
                grouped[cpu].append(r)
                votes.append(r)
            else:
                discarded[cpu] += 1
        if (not rows or rows[-1]["verdict_after_series"] != timing["status"]
                or int(timing["accepted"]) != REQUIRED * len(votes)):
            raise ValueError(f"{name}: inconsistent repeated candidate votes")
        for field in ("candidate_ns", "candidate_cpu_ns"):
            clocks = [float(r[field]) for r in votes]
            if (any(not isfinite(x) or x <= 0 for x in clocks) or
                    (median(clocks) if clocks else None) != (float(timing[field]) if timing[field] else None)):
                raise ValueError(f"{name}: repeated candidate clock differs from votes")
        result[name] = (" ".join(map(str, sorted(grouped))), discarded.total())
        per_cpu[name] = {cpu: (grouped.get(cpu, []), discarded[cpu]) for cpu in grouped.keys() | discarded.keys()}
    return result, per_cpu


def repeat_clocks(elapsed, thread, comparable=True):
    """Keep the original span rule for both aggregate and per-CPU medians."""
    wall_span = drift(*elapsed) if comparable else ""
    cpu_span = drift(*thread) if comparable else ""
    clocks = ""
    if comparable and wall_span > CONTROL_LIMIT:
        clocks = "both" if cpu_span > CONTROL_LIMIT else "elapsed"
    elif comparable and cpu_span > CONTROL_LIMIT:
        clocks = "thread"
    return (*elapsed, wall_span, *thread, cpu_span), clocks


def candidate_cores(records, name, mode, verdict, left, right):
    """Compare medians on common voting CPUs without adding or removing votes."""
    shared = set()
    for cpu in sorted(left.keys() | right.keys()):
        sides = [group.get(cpu, ([], 0)) for group in (left, right)]
        counts = [len(votes) for votes, _ in sides]
        noisy = [n for _, n in sides]
        comparable = all(counts) and verdict != "inconclusive"

        def medians(field):
            return [median(float(r[field]) for r in votes) if votes else "" for votes, _ in sides]

        clocks, shift = repeat_clocks(medians("candidate_ns"), medians("candidate_cpu_ns"), comparable)
        if comparable:
            status = "shifted" if shift else "stable"
            shared.add(status)
        elif verdict == "inconclusive":
            status = verdict
        else:
            status = "step_only" if counts[0] else "reference_only" if counts[1] else "no_votes"
        records.append((name, mode, cpu, status, *counts, *noisy, *clocks, shift))
    if verdict == "inconclusive":
        return ""
    if not shared:
        return "no_overlap"
    return "mixed" if len(shared) > 1 else shared.pop()


def candidate_repeats(out, storage, memory_only, fixtures):
    """Compare the same candidate in two independent runs with different baselines."""
    records, counts = [], Counter()
    cores, placements = [], Counter()
    core_columns = ("fixture storage cpu status step_votes reference_votes step_noisy reference_noisy "
                    "step_ns reference_ns span_pct step_cpu_ns reference_cpu_ns cpu_span_pct clocks")
    fields = "phase peak workspace source source_peak workspace_peak growth_calls"
    columns = ("fixture storage status workload " + fields + " step_rss reference_rss step_timing reference_timing "
               "step_ns reference_ns span_pct step_cpu_ns reference_cpu_ns cpu_span_pct "
               "step_cpus step_noisy reference_cpus reference_noisy placement")

    def indexed(path, names):
        rows = read(path)
        index = {r["fixture"]: r for r in rows}
        if len(rows) != len(index) or index.keys() != names:
            raise ValueError(f"{path}: missing, duplicate or unexpected candidate result")
        return index

    keys = ["workload", *("candidate_" + f for f in fields.split())]
    modes = ("ordinary", "packed") if storage == "both" else (storage,)
    for mode in modes:
        roots = [out / label / (mode if storage == "both" else "") for label in ("step", "reference")]
        coverage = read(roots[0] / "manifest-coverage.csv")
        names = {r["fixture"] for r in coverage if r["status"] == "matched"}
        if (len(names) != fixtures or len({r["fixture"] for r in coverage}) != len(coverage)
                or coverage != read(roots[1] / "manifest-coverage.csv")):
            raise ValueError(f"{mode}: inconsistent candidate coverage")
        memory = [indexed(p / "memory.csv", names) for p in roots]
        timing = [] if memory_only else [indexed(p / "comparison.csv", names) for p in roots]
        if timing:
            votes, per_cpu = zip(*(voting_cpus(p, t) for p, t in zip(roots, timing)))
        for r in coverage:
            name = r["fixture"]
            if r["status"] == "unselected":
                counts["unselected"] += 1
                cores.append((name, mode, "", "unselected", *([""] * (len(core_columns.split()) - 4))))
                placements[mode, "", "unselected", "", ""] += 1
                records.append((name, mode, "unselected", *([""] * (len(columns.split()) - 3))))
                continue
            if name not in names:
                raise ValueError(f"{name}: unknown coverage status")
            left, right = (m[name] for m in memory)
            changed = [key for key in keys if left[key] != right[key]]
            if changed:
                raise ValueError(f"{name}: repeated candidate differs in {', '.join(changed)}")
            metrics = [""] * 8
            placement = [""] * 5
            status = "not_measured"
            clocks = shared = ""
            if timing:
                pair = [t[name] for t in timing]
                decisions = [t["status"] for t in pair]
                if not set(decisions) <= {"pass", "slowdown", "inconclusive"}:
                    raise ValueError(f"{name}: unknown timing verdict")
                metrics[:2] = decisions
                status = "inconclusive"
                first, second = (report[name] for report in votes)
                placement = [*first, *second, "inconclusive"]
                if "inconclusive" not in decisions:
                    if not first[0] or not second[0]:
                        raise ValueError(f"{name}: repeated timing has no voting core")
                    placement[-1] = ("multiple" if " " in first[0] or " " in second[0] else
                                     "same" if first[0] == second[0] else "different")
                    elapsed = [float(t["candidate_ns"]) for t in pair]
                    thread = [float(t["candidate_cpu_ns"]) for t in pair]
                    if not all(isfinite(x) and x > 0 for x in (*elapsed, *thread)):
                        raise ValueError(f"{name}: invalid repeated candidate time")
                    metrics[2:], clocks = repeat_clocks(elapsed, thread)
                    status = "shifted" if clocks else "stable"
                shared = candidate_cores(cores, name, mode, status, per_cpu[0][name], per_cpu[1][name])
            else:
                cores.append((name, mode, "", status, *([""] * (len(core_columns.split()) - 4))))
            placements[mode, placement[-1], status, shared, clocks] += 1
            counts[status] += 1
            records.append((name, mode, status, *(left[k] for k in keys), left["candidate_rss"],
                            right["candidate_rss"], *metrics, *placement))
    save(out / "candidate-repeats.csv", columns, records)
    save(out / "candidate-cores.csv", core_columns, cores)
    save(out / "candidate-placement.csv", "storage placement status shared clocks fixtures",
         [(*key, n) for key, n in sorted(placements.items())])
    return counts


def compare_revisions(args):
    """Require both the latest step and the cumulative change to pass independently."""
    reports = {}
    for label, base in (("step", args.baseline), ("reference", args.reference)):
        lists = list(args.require_faster_on)
        if label == "reference":
            lists.extend(args.reference_faster_on)
        child = argparse.Namespace(**{**vars(args), "baseline": base, "reference": None,
                                      "require_faster_on": lists, "output": args.output / label})
        reports[label] = run_report(child)
    statuses = {k: v["status"] for k, v in reports.items()}
    status = overall(statuses.values())
    if status == "failed":
        return dict(status=status, storage=args.storage, comparisons=statuses,
                    errors={k: v.get("errors", v.get("error")) for k, v in reports.items() if v["status"] == "failed"})
    left, right = reports.values()
    changed = [k for k in (*COMMON, "storage") if left[k] != right[k]]
    changed.extend(f"sha256.{k}" for k, v in left["sha256"].items()
                   if k != "baseline" and right["sha256"].get(k) != v)
    changed.extend(f"targets.{k}" for k, v in left["targets"].items() if right["targets"].get(k) != v)
    if changed:
        raise ValueError(f"{', '.join(changed)} changed between comparisons")
    mode = "ordinary" if args.storage == "both" else ""
    if len({digest(args.output / label / mode / "manifest-coverage.csv") for label in reports}) != 1:
        raise ValueError("Manifest content changed between comparisons")
    repeats = candidate_repeats(args.output, args.storage, left["memory_only"], left["fixtures"])
    return dict(status=status, storage=args.storage, comparisons=statuses,
                candidate_repeats=repeats,
                required_speedups={k: v["required_speedups"] for k, v in reports.items()},
                **{k: left[k] for k in COMMON},
                sha256={k: v["sha256"] for k, v in reports.items()},
                problems={k: v["problems"] for k, v in reports.items()},
                memory_growth={k: v["memory_growth"] for k, v in reports.items()})


def run_report(args):
    if not hasattr(args, "benchmark"):
        args = argparse.Namespace(**vars(args), benchmark=Benchmark())
    args.output.mkdir(parents=True)
    path = args.output / "result.json"
    path.write_text('{"status":"incomplete"}\n')
    try:
        if getattr(args, "reference", None) is not None:
            report = compare_revisions(args)
        else:
            report = compare_both(args) if args.storage == "both" else compare(args)
    except Exception as exc:
        report = dict(status="failed", storage=args.storage, error=str(exc))
        print(f"{args.storage} comparison failed: {exc}", file=sys.stderr)
    path.write_text(json.dumps(report, indent=2) + "\n")
    if "comparisons" in report:
        print(report["status"], report["comparisons"])
    elif args.storage == "both":
        print(report["status"], report.get("modes", {}))
    elif report["status"] != "failed":
        print(report["status"], report["coverage"], report["groups"]["all"])
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("baseline", "candidate", "fixtures", "output"):
        parser.add_argument(key, type=Path)
    parser.add_argument("--cc", default="clang-22")
    parser.add_argument("--attempts", type=int, default=25)
    parser.add_argument("--jobs", type=int, default=1)
    parser.add_argument("--rotate-cpus", action="store_true",
                        help="With one job, move each retry pass to the next allowed CPU")
    parser.add_argument("--batch-ms", type=int, default=10, help="Calibration target in ms, tripled on a noisy retry")
    parser.add_argument("--retry-batches", type=int, choices=RETRY_BATCHES, default=SAMPLES,
                        help="Number of clock pairs per stage after a noisy series")
    parser.add_argument("--boundary", choices=("prepared", "snapshot"), default="snapshot")
    parser.add_argument("--storage", choices=("ordinary", "packed", "both"), default="both")
    parser.add_argument("--memory-only", action="store_true")
    parser.add_argument("--interleave", action="store_true", help="Alternate builds after each of seven batches")
    parser.add_argument("--spread-rounds", action="store_true",
                        help="Interleave independent A/B/A rounds too, using up to 15 processes per core")
    parser.add_argument("--rotate-rounds", action="store_true",
                        help="Spread rounds and rotate complete A/B/A triplets between batches")
    parser.add_argument("--retry-window", type=int, choices=(0, 12), default=0,
                        help="Start a noisy retry with 12 triplets in the same window, using 36 workers")
    parser.add_argument("--confirm-noisy", action="store_true",
                        help="After three noisy series require passes on two CPUs within six extra series")
    coverage_options(parser)
    parser.add_argument("--require-faster", action="store_true")
    parser.add_argument("--require-faster-on", action="append", type=Path, default=[], metavar="LIST",
                        help="Require a reduction in the sum of medians for each named group")
    for mode in ("ordinary", "packed"):
        parser.add_argument(f"--require-{mode}-faster-on", action="append", type=Path, default=[], metavar="LIST",
                            help=f"Require this group's sum of medians to decrease in {mode} storage only")
    parser.add_argument("--reference", type=Path, metavar="LIBRARY",
                        help="Also compare to a fixed starting revision and require both comparisons to pass")
    parser.add_argument("--reference-faster-on", action="append", type=Path, default=[], metavar="LIST",
                        help="Add an existing speed target only to the cumulative comparison")
    args = parser.parse_args()
    if args.rotate_cpus and (args.jobs != 1 or args.memory_only):
        parser.error("--rotate-cpus requires timing with --jobs 1")
    args.rotation_cpus = sorted(os.sched_getaffinity(0)) if args.rotate_cpus else []
    if args.confirm_noisy and len(args.rotation_cpus) < 2:
        parser.error("--confirm-noisy requires --rotate-cpus and at least two available CPUs")
    if args.retry_window and (not args.rotate_rounds or args.attempts < args.retry_window):
        parser.error("A wider retry requires rotation and enough attempts for the selected window")
    if args.rotate_rounds:
        args.spread_rounds = True
    if args.spread_rounds:
        args.interleave = True
    if args.jobs < 1 or args.attempts < REQUIRED or not 1 <= args.batch_ms <= 100:
        parser.error("Use positive jobs, at least five attempts and batches of 1 to 100 ms")
    if args.reference_faster_on and not args.reference:
        parser.error("--reference-faster-on requires --reference")
    if args.storage == "ordinary" and args.require_packed_faster_on:
        parser.error("--require-packed-faster-on requires packed or both storage")
    if args.storage == "packed" and args.require_ordinary_faster_on:
        parser.error("--require-ordinary-faster-on requires ordinary or both storage")
    if args.memory_only and (args.require_faster or args.require_faster_on or args.reference_faster_on
                             or args.require_ordinary_faster_on or args.require_packed_faster_on):
        parser.error("Speed targets require timing")
    report = run_report(args)
    return {"pass": 0, "inconclusive": 2}.get(report["status"], 1)


if __name__ == "__main__":
    raise SystemExit(main())
