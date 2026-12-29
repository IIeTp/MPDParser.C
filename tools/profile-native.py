#!/usr/bin/env python3
"""Profile the same Release binary used in native comparisons on Linux."""
import argparse
from collections import Counter
from contextlib import contextmanager
import csv
import json
import os
from pathlib import Path
import platform

from native_corpus import (CLOCK_LIMIT, CORE_COLUMNS, CPU_COLUMNS, build_runner, capture_library, core_delta,
                           core_ticks, coverage_options, cpu_delta, cpu_stat, cpu_stat_path, digest, inputs, measure,
                           measure_memory, save, verify, verify_inputs)
from native_lines import attribute, bindings, build_lines, instruction_report, sample_environment, transfer_ranges
import native_callers
import native_heap
import native_work


@contextmanager
def profile_cores(rotate):
    if not rotate:
        yield ()
        return
    available = os.sched_getaffinity(0)
    if not available:
        raise ValueError("No available CPU for a profile pass")
    try:
        yield tuple(sorted(available))
    finally:
        os.sched_setaffinity(0, available)


def profile(out, runner, sampler, library, rows, memory, env=None, rotate_cpus=False):
    quota = cpu_stat_path()
    pending = [(name, storage, boundary) for storage in memory for boundary in ("snapshot", "prepared")
               for name in rows if storage == "ordinary"
               or memory[storage][name]["workload"] != memory["ordinary"][name]["workload"]]
    with (profile_cores(rotate_cpus) as cores,
          (out / "batches.csv").open("w", newline="", encoding="utf-8") as file,
          (out / "clock-checks.csv").open("w", newline="", encoding="utf-8") as checks,
          (out / "timing.csv").open("w", newline="", encoding="utf-8") as times,
          (out / "addresses.csv").open("w", newline="", encoding="utf-8") as events,
          (out / "outside-batch.csv").open("w", newline="", encoding="utf-8") as outside):
        raw, timing = csv.writer(file), csv.writer(times)
        audit = csv.writer(checks)
        audit.writerow((*"fixture storage boundary action attempt median_ns thread_ns gap_pct decision".split(),
                        *CPU_COLUMNS, "cpu", *CORE_COLUMNS))
        addresses, excluded = csv.writer(events), csv.writer(outside)
        raw.writerow("fixture storage boundary action attempt batch iterations elapsed_ns thread_ns".split())
        timing.writerow("fixture storage boundary workload median_ns thread_ns samples outside_batch".split())
        for writer in (addresses, excluded):
            writer.writerow(("fixture storage boundary phase module address operation origin return_module "
                             "return_pc parent_pc history_api history_return samples").split())
        # Defer retries until the other inputs have run. A single burst of
        # contention must not consume every attempt for one manifest.
        for attempt in range(1, 4):
            cpu_id = cores[(attempt - 1) % len(cores)] if cores else ""
            if cores:
                os.sched_setaffinity(0, {cpu_id})
            retry = []
            for key in pending:
                name, storage, boundary = key
                work = memory[storage][name]["workload"]
                entry = rows[name][0]
                label = "time" if attempt == 1 else "long"
                ticks = core_ticks(cpu_id)
                before = cpu_stat(quota)
                wall, cpu, batches, _ = measure(runner, library, entry, label, boundary, storage, work)
                pressure = cpu_delta(before, cpu_stat(quota))
                core = core_delta(ticks, core_ticks(cpu_id))
                raw.writerows((*key, label, attempt, i, *b) for i, b in enumerate(batches, 1))
                gap = abs(wall - cpu) * 100 / wall
                audit.writerow((*key, label, attempt, wall, cpu, gap,
                                "clock_gap" if gap > CLOCK_LIMIT else "accepted", *pressure, cpu_id, *core))
                checks.flush()
                if gap > CLOCK_LIMIT:
                    retry.append(key)
                    continue
                _, _, batches, pcs = measure(sampler, library, entry, "sample", boundary, storage, work, env=env)
                raw.writerows((*key, "sample", attempt, i, *b) for i, b in enumerate(batches, 1))
                counts = Counter(tuple(pc[1:]) for pc in pcs)
                skipped = 0
                for site, n in counts.items():
                    if site[1] == str(library) and site[5] == "parser":
                        fields = (*site[:5], "", "0", site[6], *site[7:])
                    else:
                        fields = (*site[:7], "0", *site[7:])
                    if site[0] == "outside-batch":
                        excluded.writerow((*key, *fields, n))
                        skipped += n
                    else:
                        addresses.writerow((*key, *fields, n))
                timing.writerow((*key, work, wall, cpu, len(pcs) - skipped, skipped))
                for stream in (file, times, events, outside):
                    stream.flush()
            print(f"Profile pass {attempt}, {len(pending) - len(retry)} accepted, {len(retry)} clock gaps", flush=True)
            if not retry:
                return cores
            pending = retry
        raise ValueError(f"{len(pending)} persistent clock gaps during profiling, first {pending[0]}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("library", type=Path)
    parser.add_argument("fixtures", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--lines", type=Path, help="Corresponding build with DWARF line tables")
    parser.add_argument("--cc", default="clang-22")
    parser.add_argument("--jobs", type=int, default=3, help="Build parallelism only")
    parser.add_argument("--rotate-cpus", action="store_true",
                        help="Pin each pass to the next CPU in the allowed affinity set")
    parser.add_argument("--no-work", action="store_true", help="Profile an external library without work counters")
    coverage_options(parser)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    out = args.output.resolve()
    out.mkdir(parents=True)
    path = out / "result.json"
    path.write_text('{"status":"incomplete"}\n')
    try:
        report = collect(args, out)
    except Exception as exc:
        path.write_text(json.dumps({"status": "failed", "error": str(exc)}) + "\n")
        raise
    path.write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))


def collect(args, out):
    runner = out / "bench"
    sampler = out / "sampler"
    rows, coverage = inputs(args.fixtures, out, args.require_full_corpus)
    library, expected = capture_library(args.library, out, "profile")
    build_runner(runner, args.cc)
    files = {"library": library, "runner": runner, "sampler": sampler, "fixtures": args.fixtures}
    if not args.no_work:
        native_work.verify_release(library, out / "release", args.cc, args.jobs)
        files["counter"], files["count"] = native_work.build(out / "count", args.cc, args.jobs)
        files["heap"] = out / "heap"
        native_heap.build(files["heap"], args.cc)
    if args.lines:
        files["lines"] = args.lines.resolve()
    elif not args.no_work:
        files["lines"] = build_lines(out / "release/libmpdparser_c.so", out / "lines", args.cc, args.jobs)
    if not args.no_work and platform.machine() == "x86_64":
        files["unwind"], files["frames"] = native_callers.build_frames(out, library, args.cc, args.jobs)
        files["rules"] = out / "frame-rules.csv"
    build_runner(sampler, args.cc, sampler=True, frame_table=files.get("frames"))
    hashes = {p: digest(p) for p in files.values()}
    hashes[args.library] = expected
    hashes[library] = expected
    urls = verify(runner, library, args.fixtures, rows, out / "reference")
    if (verify(sampler, library, args.fixtures, rows, out / "sampled") != urls or
            digest(out / "reference/content.csv") != digest(out / "sampled/content.csv")):
        raise ValueError("Sampling executable changed the native results")
    memory = {store: measure_memory(runner, library, rows, out, store) for store in ("ordinary", "packed")}
    work = None
    if not args.no_work:
        traced = verify(files["heap"], library, args.fixtures, rows, out / "traced")
        if (traced != urls or any(digest(out / "traced" / f) != digest(out / "reference" / f)
                                  for f in ("content.csv", "verify-memory.csv"))):
            raise ValueError("Heap tracing changed the native results or tracked peaks")
        heap = native_heap.collect(out, files["heap"], library, rows, memory)
        observed = verify(files["counter"], files["count"], args.fixtures, rows, out / "counted")
        if (observed != urls or
                digest(out / "reference/content.csv") != digest(out / "counted/content.csv")):
            raise ValueError("Counting changed the native results")
        packed = {n for n, r in memory["packed"].items() if r["workload"] != memory["ordinary"][n]["workload"]}
        native_work.collect(out, files["counter"], files["count"], rows, packed)
        native_work.collect(out, files["counter"], files["count"], rows, packed, "prepared")
        prepared = native_work.check_prepared(out, memory, packed)
        edges, counters = native_work.trace(out, files["count"])
        work = dict(edges=edges, counters=counters, prepared_workloads=len(prepared), **heap, **native_work.summarize(out),
                    **native_work.check_coverage(out, rows, packed), **native_work.dash_sizing(out, rows))
        native_heap.check_media_rows(out, packed)
        native_heap.check_packed_urls(out, packed)
    entries, modules = bindings(out, sampler, library)
    shared = {}
    ranges = transfer_ranges(entries, shared)
    save(out / "transfer-blocks.csv", "module entry start end symbols",
         ((module, hex(entry), hex(start), hex(end), "/".join(sorted(names)))
          for module, data in shared.items() for entry, (start, end, names) in data.items()))
    cores = profile(out, runner, sampler, library, rows, memory, sample_environment(entries, ranges, shared),
                    args.rotate_cpus)
    attribution = attribute(out, sampler, library, files.get("lines"), entries, ranges, shared)
    attribution["instructions"] = instruction_report(out, sampler, library, attribution["owner_samples"]["instruction"])
    if work is not None:
        work["variable_scans"] = native_work.variable_scans(out, rows)
    if work is not None and platform.machine() == "x86_64":
        attribution.update(native_work.link_paths(out, library, files["count"], files["lines"], prepared))
        attribution["delimiter_costs"] = native_work.delimiter_costs(out, prepared)
        attribution["hls_run_costs"] = native_work.hls_run_costs(out, prepared)
        attribution["hls_append_costs"] = native_work.hls_append_costs(out, prepared)
        attribution["hls_geometry_costs"] = native_work.hls_geometry_costs(out, prepared)
        attribution["hls_part_costs"] = native_work.hls_part_costs(out, prepared)
        attribution["hls_snapshot_costs"] = native_work.hls_snapshot_costs(out, prepared)
        attribution["hls_range_costs"] = native_work.hls_range_costs(out, prepared)
        attribution["hls_decimal_costs"] = native_work.hls_decimal_costs(out, prepared)
        attribution["hls_source_costs"] = native_work.hls_source_costs(out)
        attribution["hls_retention_costs"] = native_work.hls_retention_costs(out, prepared)
        attribution["transfer_costs"] = native_work.transfer_costs(out, prepared)
        attribution["equality_costs"] = native_work.equality_costs(out, prepared)
        attribution["url_cache_costs"] = native_work.url_cache_costs(out, prepared)
        attribution["url_resolver_costs"] = native_work.url_resolver_costs(out, prepared)
        attribution["url_marker_costs"] = native_work.url_marker_costs(out, prepared)
        attribution["url_scheme_costs"] = native_work.url_scheme_costs(out, prepared)
        attribution["hls_url_costs"] = native_work.hls_probe_costs(out, prepared)
        attribution["hls_token_costs"] = native_work.hls_token_costs(out, prepared)
        attribution["hls_event_costs"] = native_work.hls_event_costs(out, prepared)
        attribution["hls_media_costs"] = native_work.hls_media_costs(out, prepared)
        attribution["hls_variable_costs"] = native_work.hls_variable_costs(out, prepared)
        attribution["hls_expansion_costs"] = native_work.hls_expansion_costs(out, prepared)
        attribution["xml_scan_costs"] = native_work.xml_scan_costs(out, prepared)
        attribution["xml_control_costs"] = native_work.xml_control_costs(out, prepared)
        attribution["xml_resolution_costs"] = native_work.xml_resolution_costs(out, prepared)
        attribution["utf8_costs"] = native_work.utf8_costs(out, prepared)
        attribution["cost_coverage"] = native_work.cost_coverage(out)
        attribution["owner_units"] = native_work.owner_units(out)
        attribution["cost_gaps"] = native_work.cost_gaps(out)
    verify_inputs({}, modules)
    verify_inputs(rows, hashes)
    return dict(status="pass", coverage=coverage, sha256={k: hashes[v] for k, v in files.items()},
                urls=urls, attribution=attribution, work=work, profile_cpus=cores)


if __name__ == "__main__":
    main()
