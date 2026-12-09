#!/usr/bin/env python3
"""Verify cross-runtime corpus results and collect native memory and release measurements."""

import argparse
import csv
import re
from collections import Counter
from itertools import zip_longest
from math import isfinite
from pathlib import Path


RUNTIMES = ("win-x64", "win-arm64", "linux-x64", "linux-arm64")
RESULT_FIELDS = [
    "document", "fixture", "format", "input_bytes", "projected", "segments", "url_bytes",
    "content_fingerprint", "passed",
]
CONTENT_FIELDS = ["fixture", "content_fingerprint"]
EXPECTED_CONTENT = Path(__file__).with_name("MPDParser.NativeCorpus") / "expected-content.csv"
EXPECTED_HISTORICAL_CONTENT = EXPECTED_CONTENT.with_name("expected-historical-content.csv")
MEMORY_FIELDS = [
    "fixture", "format", "input_bytes", "peak_tracked_heap_bytes", "peak_source_buffer_bytes",
    "peak_other_tracked_heap_bytes", "heap_growth_calls", "peak_phase",
]
SPEED_FIELDS = [
    "fixture", "format", "input_bytes", "workload", "samples", "iterations", "median_ns", "min_ns", "max_ns",
    "parse_source_bytes", "parse_workspace_bytes",
]
RUNNER_FIELDS = ["runtime", "runner_os", "runner_arch", "image_os", "image_version", "cpu", "compiler"]
TIMING_SAMPLES = 7
WORKLOADS = {
    "DASH": {"dash_snapshot"},
    "HLS": {"hls_streamed_master", "hls_compact_media", "hls_packed_media_context", "hls_packed_delta"},
}


def read_results(path):
    with path.open(encoding="utf-8-sig", newline="") as stream:
        rows = list(csv.reader(stream))
    if not rows or rows[0] != RESULT_FIELDS:
        raise ValueError(f"{path}: unexpected corpus header")
    fixtures = {}
    for row in rows[1:]:
        if not row or row[-1] != "1":
            raise ValueError(f"{path}: corpus check did not pass: {row}")
        if row[0] != "document":
            continue
        if (len(row) != len(RESULT_FIELDS) or row[1] in fixtures or row[2] not in WORKLOADS
                or not re.fullmatch(r"[0-9a-f]{16}", row[-2])):
            raise ValueError(f"{path}: malformed or duplicate document row: {row}")
        fixtures[row[1]] = (row[2], row[3])
    if not fixtures:
        raise ValueError(f"{path}: no manifest results")
    return rows, fixtures


def read_csv(path, fields):
    with path.open(encoding="utf-8-sig", newline="") as stream:
        reader = csv.DictReader(stream)
        if reader.fieldnames != fields:
            raise ValueError(f"{path}: unexpected CSV header")
        rows = list(reader)
    if any(None in row or None in row.values() for row in rows):
        raise ValueError(f"{path}: malformed CSV row")
    return rows


def manifest_counts(fixtures):
    counts = Counter(kind for kind, _ in fixtures.values())
    return f"{len(fixtures)} manifests ({counts['DASH']} DASH, {counts['HLS']} HLS)"


def check_manifest_content(rows, historical=False):
    assertions = read_csv(EXPECTED_CONTENT, CONTENT_FIELDS)
    if historical:
        assertions.extend(read_csv(EXPECTED_HISTORICAL_CONTENT, CONTENT_FIELDS))
    expected = {row["fixture"]: row["content_fingerprint"] for row in assertions}
    if len(expected) != len(assertions):
        raise ValueError("Duplicate manifest expectation")
    actual = {row[1]: row[-2] for row in rows[1:] if row[0] == "document"}
    if actual.keys() != expected.keys():
        missing = sorted(expected.keys() - actual.keys())
        extra = sorted(actual.keys() - expected.keys())
        raise ValueError(f"Manifest expectations differ from the corpus. Missing results: {missing}. "
                         f"Missing expectations: {extra}.")
    changed = [f"{path}: expected {expected[path]}, got {actual[path]}"
               for path in expected if actual[path] != expected[path]]
    if changed:
        raise ValueError("Manifest content changed:\n" + "\n".join(changed))


def read_fixture_metrics(path, fields, fixtures):
    rows = read_csv(path, fields)
    if len(rows) != len(fixtures) or {
        row["fixture"]: (row["format"], row["input_bytes"]) for row in rows
    } != fixtures:
        raise ValueError(f"{path}: measurement rows do not match the manifest results")
    return rows


def read_memory(path, fixtures):
    rows = read_fixture_metrics(path, MEMORY_FIELDS, fixtures)
    for row in rows:
        if any(int(row[key]) < 0 for key in MEMORY_FIELDS[2:-1]):
            raise ValueError(f"{path}: negative memory metric for {row['fixture']}")
    return rows


def compare_results(runtime, reference, actual):
    for index, (expected, observed) in enumerate(zip_longest(reference, actual), start=1):
        if expected != observed:
            raise ValueError(f"{runtime}: corpus row {index} differs from win-x64: "
                             f"expected {expected}, got {observed}")


def read_process_memory(path):
    with path.open(encoding="utf-8-sig", newline="") as stream:
        rows = list(csv.reader(stream))
    if len(rows) != 2 or rows[0] != ["peak_process_resident_bytes"] or len(rows[1]) != 1:
        raise ValueError(f"{path}: unexpected process memory report")
    peak = int(rows[1][0])
    if peak <= 0:
        raise ValueError(f"{path}: invalid process memory peak")
    return peak


def read_speed(path, fixtures):
    rows = read_fixture_metrics(path, SPEED_FIELDS, fixtures)
    for row in rows:
        message = f"{path}: invalid speed measurement for {row['fixture']}"
        try:
            samples, iterations = int(row["samples"]), int(row["iterations"])
            minimum, median, maximum = (float(row[key]) for key in ("min_ns", "median_ns", "max_ns"))
            source, workspace = int(row["parse_source_bytes"]), int(row["parse_workspace_bytes"])
            input_bytes = int(row["input_bytes"])
        except ValueError as error:
            raise ValueError(message) from error
        if (row["workload"] not in WORKLOADS.get(row["format"], ()) or samples != TIMING_SAMPLES or iterations < 1
                or not isfinite(maximum) or not 0 < minimum <= median <= maximum
                or source <= 0 or source != input_bytes or workspace < 0):
            raise ValueError(message)
    return {row["fixture"]: row for row in rows}


def read_runner(path, runtime):
    rows = read_csv(path, RUNNER_FIELDS)
    os_id, arch = runtime.split("-")
    os_name = "windows" if os_id == "win" else "linux"
    if len(rows) != 1:
        raise ValueError(f"{path}: expected one runner record")
    runner = rows[0]
    if (runner["runtime"] != runtime or runner["runner_os"].lower() != os_name
            or runner["runner_arch"].lower() != arch or not all(runner[key].strip() for key in ("cpu", "compiler"))):
        raise ValueError(f"{path}: runner record does not match {runtime}")
    return runner


def write_release_reports(inputs, output, fixtures, memory_reports):
    rows = []
    workloads = {}
    for runtime in RUNTIMES:
        directory = inputs / f"report-{runtime}"
        speed = read_speed(directory / "speed.csv", fixtures)
        runner = read_runner(directory / "runner.csv", runtime)
        memory = {row["fixture"]: row for row in memory_reports[runtime]}
        for fixture in fixtures:
            sample = speed[fixture]
            if sample["workload"] != workloads.setdefault(fixture, sample["workload"]):
                raise ValueError(f"{directory / 'speed.csv'}: workload differs from win-x64 for {fixture}")
            rows.append({**runner, **memory[fixture], **sample})

    fields = [*RUNNER_FIELDS, *SPEED_FIELDS, *MEMORY_FIELDS[3:]]
    with (output / "manifest-performance.csv").open("w", encoding="utf-8", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=fields)
        writer.writeheader()
        writer.writerows(rows)

    linux = [row for row in rows if row["runtime"] == "linux-x64"]
    runner = linux[0]
    image = " ".join(value for value in (runner["image_os"], runner["image_version"]) if value)
    environment = " / ".join(" ".join(value.split()) for value in (image, runner["cpu"], runner["compiler"]) if value)
    notes = [
        "## Manifest performance on Linux x64",
        "",
        f"GitHub-hosted runner. {environment}.",
        "",
        "Timing starts with manifest bytes in memory and measures the native DASH snapshot or the HLS streamed "
        "master, compact media or packed delta reader with pre-sized, reused buffers. The previous snapshot for a "
        "delta is already parsed. File I/O, sizing, allocation, output validation, and lazy row and URL reconstruction "
        "are outside the measured interval.",
        f"Median and range are per-parse values from {TIMING_SAMPLES} warm batches targeting 10 ms each on the same runner.",
        "Parser workspace counts the reusable caller buffers for the measured reader. Add the input column for total "
        "retained heap in the timed pass. Verification peak includes the source and all live verification workspaces, "
        "including alternate representations compared by the corpus. Both exclude stack, allocator overhead, and runtime memory.",
        "",
        "| Fixture | Format | Input (B) | Median (µs) | Min–max (µs) | Parser workspace (KiB) | Verification peak (KiB) |",
        "| --- | --- | ---: | ---: | ---: | ---: | ---: |",
    ]
    for row in linux:
        name = row["fixture"].replace("|", r"\|")
        median, minimum, maximum = (float(row[key]) / 1000 for key in ("median_ns", "min_ns", "max_ns"))
        workspace = int(row["parse_workspace_bytes"]) / 1024
        verification_peak = int(row["peak_tracked_heap_bytes"]) / 1024
        notes.append(f"| `{name}` | {row['format']} | {int(row['input_bytes']):,} | {median:.3f} | "
                     f"{minimum:.3f}–{maximum:.3f} | {workspace:,.3f} | {verification_peak:,.3f} |")
    (output / "release-linux-x64.md").write_text("\n".join(notes) + "\n", encoding="utf-8")


def summarize(inputs, output, release=False, historical=False):
    baseline, fixtures = read_results(inputs / "report-win-x64" / "corpus-native.csv")
    check_manifest_content(baseline, historical)
    output.mkdir(parents=True, exist_ok=True)
    with (output / "corpus-results.csv").open("w", encoding="utf-8", newline="") as stream:
        csv.writer(stream).writerows(row for row in baseline if row[0] == "document")
    summary = [
        "## Native manifest corpus",
        "",
        f"All {manifest_counts(fixtures)} match the expected content fingerprints. "
        f"Manifest results and {len(baseline) - len(fixtures) - 1} extra checks agree across all runtimes.",
        "",
        "| Runtime | Peak tracked heap (bytes) | Fixture | Phase | Peak process resident bytes |",
        "| --- | ---: | --- | --- | ---: |",
    ]
    process_memory = []
    memory_reports = {}
    with (output / "manifest-memory.csv").open("w", encoding="utf-8", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=["runtime", *MEMORY_FIELDS])
        writer.writeheader()
        for runtime in RUNTIMES:
            directory = inputs / f"report-{runtime}"
            rows, _ = read_results(directory / "corpus-native.csv")
            compare_results(runtime, baseline, rows)
            memory = read_memory(directory / "memory.csv", fixtures)
            memory_reports[runtime] = memory
            writer.writerows({"runtime": runtime, **row} for row in memory)
            peak = max(memory, key=lambda row: int(row["peak_tracked_heap_bytes"]))
            resident = read_process_memory(directory / "process-memory.csv")
            process_memory.append((runtime, resident))
            summary.append(f"| {runtime} | {int(peak['peak_tracked_heap_bytes']):,} | "
                           f"`{peak['fixture']}` | {peak['peak_phase']} | {resident:,} |")
    with (output / "process-memory.csv").open("w", encoding="utf-8", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(["runtime", "peak_process_resident_bytes"])
        writer.writerows(process_memory)
    summary.extend([
        "",
        "Tracked heap counts live requested payload bytes for source and corpus workspaces.",
        "Process residency covers the entire corpus runner, including code, runtime, and stack.",
    ])
    (output / "summary.md").write_text("\n".join(summary) + "\n", encoding="utf-8")
    if release:
        write_release_reports(inputs, output, fixtures, memory_reports)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("inputs", type=Path, nargs="?")
    parser.add_argument("output", type=Path, nargs="?")
    parser.add_argument("--release", action="store_true", help="Require timing and runner reports for all runtimes")
    parser.add_argument("--historical", action="store_true", help="Require the historical DASH and HLS fixtures")
    parser.add_argument("--check-content", type=Path, metavar="CORPUS_CSV",
                        help="Check fingerprints in a single native corpus report")
    args = parser.parse_args()
    try:
        if args.check_content:
            if args.inputs or args.output or args.release:
                parser.error("--check-content takes only a corpus CSV")
            rows, fixtures = read_results(args.check_content)
            check_manifest_content(rows, args.historical)
            print(f"Content fingerprints match for {manifest_counts(fixtures)}.")
        else:
            if not args.inputs or not args.output:
                parser.error("supply inputs and output, or use --check-content")
            summarize(args.inputs, args.output, args.release, args.historical)
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")
