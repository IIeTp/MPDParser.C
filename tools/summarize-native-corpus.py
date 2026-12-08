#!/usr/bin/env python3
"""Verify cross-runtime corpus results and collect native memory measurements."""

import argparse
import csv
from itertools import zip_longest
from pathlib import Path


RUNTIMES = (
    "win-x64", "win-arm64", "linux-x64", "linux-arm64", "osx-x64", "osx-arm64",
)
RESULT_FIELDS = [
    "document", "fixture", "format", "input_bytes", "projected", "segments", "url_bytes", "passed",
]
MEMORY_FIELDS = [
    "fixture", "format", "input_bytes", "peak_tracked_heap_bytes", "peak_source_buffer_bytes",
    "peak_other_tracked_heap_bytes", "heap_growth_calls", "peak_phase",
]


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
        if len(row) != len(RESULT_FIELDS) or row[1] in fixtures:
            raise ValueError(f"{path}: malformed or duplicate document row: {row}")
        fixtures[row[1]] = (row[2], row[3])
    if not fixtures:
        raise ValueError(f"{path}: no manifest results")
    return rows, fixtures


def read_memory(path, fixtures):
    with path.open(encoding="utf-8-sig", newline="") as stream:
        reader = csv.DictReader(stream)
        if reader.fieldnames != MEMORY_FIELDS:
            raise ValueError(f"{path}: unexpected memory header")
        rows = list(reader)
    if len(rows) != len(fixtures) or {
        row["fixture"]: (row["format"], row["input_bytes"]) for row in rows
    } != fixtures:
        raise ValueError(f"{path}: memory rows do not match the manifest results")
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


def summarize(inputs, output):
    baseline, fixtures = read_results(inputs / "report-win-x64" / "corpus-native.csv")
    output.mkdir(parents=True, exist_ok=True)
    with (output / "corpus-results.csv").open("w", encoding="utf-8", newline="") as stream:
        csv.writer(stream).writerows(row for row in baseline if row[0] == "document")
    summary = [
        "## Native manifest corpus",
        "",
        f"All {len(fixtures)} manifests and {len(baseline) - len(fixtures) - 1} extra checks "
        "have matching report rows on all runtimes.",
        "",
        "| Runtime | Peak tracked heap (bytes) | Fixture | Phase | Peak process resident bytes |",
        "| --- | ---: | --- | --- | ---: |",
    ]
    process_memory = []
    with (output / "manifest-memory.csv").open("w", encoding="utf-8", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=["runtime", *MEMORY_FIELDS])
        writer.writeheader()
        for runtime in RUNTIMES:
            directory = inputs / f"report-{runtime}"
            rows, _ = read_results(directory / "corpus-native.csv")
            compare_results(runtime, baseline, rows)
            memory = read_memory(directory / "memory.csv", fixtures)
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


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("inputs", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        summarize(args.inputs, args.output)
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")
