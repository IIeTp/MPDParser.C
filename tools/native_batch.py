#!/usr/bin/env python3
"""Check concurrent native reads against direct calls and measure whole-batch throughput."""
import argparse
from contextlib import ExitStack
import json
import os
from pathlib import Path
from statistics import median
import subprocess
from tempfile import TemporaryDirectory

from native_corpus import (CLOCK_LIMIT, SAMPLES, STAGES, build_runner, capture_library, coverage_options,
                           digest, inputs, save, summary, url_records, verify_inputs)
from native_schedule import CONTROL_LIMIT, REQUIRED, change, drift, gap


def parse_metrics(text, rows, workers, repeats):
    lines = [line.split("\t") for line in text.splitlines()]
    n = len(rows)
    if len(lines) != n + repeats + 2:
        raise ValueError(f"Incomplete batch report for {n} inputs")
    retained = []
    for name, line in zip(rows, lines[:n], strict=True):
        tag, fixture, kind, source, workspace = line
        kinds = (0,) if name.endswith(".mpd") else (2, 3, 4)
        if (tag != "fixture" or fixture != name or int(kind) not in kinds or
                int(source) <= 0 or int(workspace) < 0):
            raise ValueError(f"{name}: wrong batch order or buffer sizes")
        retained.append((fixture, int(kind), int(source), int(workspace)))
    clocks = []
    for i, line in enumerate(lines[n:-1]):
        tag, index, used, wall, cpu = line
        if (tag != "sample" or int(index) != i or int(used) != min(workers or 1, n)
                or min(int(wall), int(cpu)) <= 0):
            raise ValueError(f"Invalid clock pair or worker count in batch sample {i}")
        clocks.append((int(wall), int(cpu)))
    tag, *sizes = lines[-1]
    memory = tuple(map(int, sizes))
    source, workspace, driver, rss = memory
    if (tag != "memory" or min(driver, rss) <= 0 or source != sum(r[2] for r in retained)
            or workspace != sum(r[3] for r in retained)):
        raise ValueError("Batch memory totals disagree with the individual inputs")
    return retained, clocks, memory


def check_output(content, diagnostics, rows, workers, repeats):
    documents, order = summary["read_results"](content)
    if list(order) != list(rows) or len(documents) != len(rows) + 1:
        raise ValueError("Missing or reordered batch output")
    for record in documents[1:]:
        entry, _, expected = rows[record[1]]
        if (record[-2] != expected or int(record[3]) != Path(entry[1]).stat().st_size or
                record[2] != ("DASH" if entry[0].endswith(".mpd") else "HLS")):
            raise ValueError(f"{entry[0]}: batch content or input size differs from the registry")
    retained, clocks, memory = parse_metrics(diagnostics, rows, workers, repeats)
    return (digest(content), retained, memory[:3]), clocks, memory


def run_stages(runner, lib, fixtures, rows, storage, limits, directory, repeats):
    # Each child retains its own inputs and heap. Only one child is released
    # at a time, including the first call that faults in untouched output pages.
    env = os.environ.copy()
    env.pop("MPD_CORPUS_URL_TRACE", None)
    if not repeats:
        env["MPD_CORPUS_URL_TRACE"] = str(directory / "urls.bin")
    content = directory / "content.csv"
    children, results = [], []
    with ExitStack() as stack:
        for i, workers in enumerate(limits):
            args = [runner, lib, fixtures, "--batch", storage, str(workers), str(len(rows)), str(repeats)]
            log = directory / f"metrics-{i}.txt"
            with log.open("wb") as file:
                child = stack.enter_context(subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                                             stderr=file, env=env, text=True))
            stack.callback(child.kill)
            children.append((child, log, workers))
            if repeats:
                if child.stdout.readline() != "ready\n":
                    raise ValueError(f"Batch preparation failed\n{log.read_text()[-1200:]}")
                if not workers:
                    os.sched_setaffinity(child.pid, {min(os.sched_getaffinity(0))})
        if repeats:
            for _ in range(repeats + 1):
                for child, log, _ in children:
                    child.stdin.write("x")
                    child.stdin.flush()
                    if child.stdout.readline() != "done\n":
                        raise ValueError(f"Incomplete batch sample\n{log.read_text()[-1200:]}")
        for child, log, workers in children:
            output, _ = child.communicate(input="v" if repeats else None)
            diagnostics = log.read_text()
            if child.returncode:
                raise ValueError(f"Batch runner exited with {child.returncode}\n{diagnostics[-1200:]}")
            content.write_text(output, encoding="utf-8")
            results.append(check_output(content, diagnostics, rows, workers, repeats))
    return results


def comparison(stages):
    # Process CPU time covers every worker. Only the single-thread controls
    # should match elapsed time. Reject drift and preemption in either control.
    (a, x), (b, y), (c, z) = stages
    control = (a + c) / 2
    variation = drift(a, c)
    clock_gap = max(gap(a, x), gap(c, z))
    return dict(control_ns=control, batch_ns=b, control_cpu_ns=(x + z) / 2, batch_cpu_ns=y,
                drift_pct=variation, control_gap_pct=clock_gap, elapsed_change_pct=change(control, b),
                cpu_change_pct=change((x + z) / 2, y), speedup=control / b, cpu_per_wall=y / b,
                accepted=variation <= CONTROL_LIMIT and clock_gap <= CLOCK_LIMIT)


def check_mode(runner, lib, args, rows, mode, temp):
    out = args.output / mode
    out.mkdir()
    attempts, samples = [], []

    def run(workers):
        result, = run_stages(runner, lib, args.fixtures, rows, mode, [workers], temp, 0)
        return result

    expected, _, memory = run(0)
    save(out / "inputs.csv", "fixture kind source_bytes workspace_bytes", expected[1])
    (temp / "content.csv").replace(out / "content.csv")
    trace = temp / "urls.bin"
    urls = url_records(trace, rows)
    url_hash = digest(trace)
    save(out / "hls-urls.csv", "fixture urls resolved_bytes", urls)
    checks = [(0, *memory)]
    for workers in (1, args.workers):
        result, _, memory = run(workers)
        if result != expected or digest(trace) != url_hash:
            raise ValueError(f"{mode}, {workers} workers: output, HLS URLs or retained memory changed")
        checks.append((workers, *memory))
    save(out / "checks.csv", "workers source_bytes workspace_bytes driver_bytes rss_bytes", checks)
    report = dict(checked=len(rows), content_sha256=expected[0], url_sha256=url_hash,
                  urls=sum(r[1] for r in urls), resolved_bytes=sum(r[2] for r in urls),
                  source_bytes=memory[0], workspace_bytes=memory[1], driver_bytes=memory[2])
    if args.check_only:
        return report

    accepted = []
    resident = {s: [] for s in STAGES}
    limits = (0, args.workers, 0)
    report.update(control_cpu=min(os.sched_getaffinity(0)), batch_cpus=sorted(os.sched_getaffinity(0)))
    for number in range(1, 13):
        stages = []
        runs = run_stages(runner, lib, args.fixtures, rows, mode, limits, temp, SAMPLES)
        for stage, workers, (result, clocks, memory) in zip(STAGES, limits, runs, strict=True):
            if result != expected:
                raise ValueError(f"{mode}, round {number}, {stage}: content or memory changed")
            resident[stage].append(memory[3])
            samples.extend((number, stage, workers, i, *pair, memory[3]) for i, pair in enumerate(clocks))
            stages.append(tuple(map(median, zip(*clocks[1:], strict=True))))
        pair = comparison(stages)
        attempts.append(dict(round=number, **pair))
        save(out / "samples.csv", "round stage workers sample elapsed_ns cpu_ns rss_bytes", samples)
        save(out / "rounds.csv", " ".join(attempts[0]), (a.values() for a in attempts))
        if pair["accepted"]:
            accepted.append(pair)
        print(f"{mode}: {len(accepted)}/{REQUIRED} valid rounds in {number} attempts", flush=True)
        if len(accepted) == REQUIRED:
            break
    report.update(rounds=len(attempts), accepted=len(accepted), timing="inconclusive",
                  direct_peak_rss_bytes=max(resident["before"] + resident["control"]),
                  batch_peak_rss_bytes=max(resident["after"]))
    if len(accepted) == REQUIRED:
        fields = ("control_ns", "batch_ns", "elapsed_change_pct", "cpu_change_pct", "speedup", "cpu_per_wall")
        report.update({key: median(r[key] for r in accepted) for key in fields})
        report["speedup_mad_pct"] = median(gap(report["speedup"], r["speedup"]) for r in accepted)
        if report["speedup_mad_pct"] <= CONTROL_LIMIT:
            report["timing"] = "measured"
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("library", type=Path)
    parser.add_argument("fixtures", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--cc", default="clang-22")
    parser.add_argument("--workers", type=int, default=4)
    parser.add_argument("--check-only", action="store_true", help="Verify all results without repeated timing")
    coverage_options(parser)
    args = parser.parse_args()
    if not 2 <= args.workers <= 32:
        parser.error("--workers must be between 2 and 32")
    args.output.mkdir(parents=True)
    rows, coverage = inputs(args.fixtures, args.output, args.require_full_corpus)
    library, sha = capture_library(args.library, args.output, "batch")
    runner = args.output / "batch-runner"
    build_runner(runner, args.cc, manifest_batch=True)
    artifacts = {library: sha, args.library: sha, runner: digest(runner), args.fixtures: digest(args.fixtures)}
    report = dict(coverage=coverage, requested_workers=args.workers, workers=min(len(rows), args.workers),
                  library_sha256=sha, runner_sha256=artifacts[runner], fixtures_sha256=artifacts[args.fixtures])
    with TemporaryDirectory(dir=args.output) as directory:
        for mode in ("ordinary", "packed"):
            report[mode] = check_mode(runner, library, args, rows, mode, Path(directory))
            print(mode, json.dumps(report[mode]), flush=True)
    if report["ordinary"]["url_sha256"] != report["packed"]["url_sha256"]:
        raise ValueError("Resolved HLS URLs differ across storage modes")
    verify_inputs(rows, artifacts)
    (args.output / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
