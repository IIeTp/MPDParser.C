"""Manifest identities, full output verification and isolated native measurements."""
import csv
from hashlib import sha256
import os
from pathlib import Path
import runpy
import shutil
from statistics import median
import struct
import subprocess

TOOLS = Path(__file__).resolve().parent
CORPUS = TOOLS / "MPDParser.NativeCorpus"
NATIVE = TOOLS.parent / "native/MPDParser.C"
summary = runpy.run_path(str(TOOLS / "summarize-native-corpus.py"))
STAGES = ("before", "after", "control")
CLOCK_LIMIT = 3.0
SAMPLES = summary["TIMING_SAMPLES"]
RETRY_BATCHES = (SAMPLES, 3 * SAMPLES, 5 * SAMPLES)
DRIVER_CALLS = ("malloc", "calloc", "realloc", "free", "fopen", "fclose", "fread", "fseek")
HISTORY_PHASES = ("hls-history-read", "hls-history-seek-read")
HISTORY_APIS = {f"mpd_hls_{action}_packed_media_source{context}_utf8"
                for action in ("prepare", "read_prepared") for context in ("", "_with_context")}
CPU_COLUMNS = ("cgroup_periods", "cgroup_throttled_periods", "cgroup_throttled_us")
CORE_COLUMNS = ("cpu_ticks", "steal_ticks")


def core_ticks(cpu, path=Path("/proc/stat")):
    """Read the eight non-overlapping Linux CPU time fields for a pinned worker."""
    if cpu == "":
        return None
    try:
        label = f"cpu{cpu}"
        with path.open(encoding="ascii") as source:
            for line in source:
                fields = line.split()
                if fields and fields[0] == label:
                    # The extra guest counters are already included in user and nice.
                    ticks = tuple(map(int, fields[1:9]))
                    return ticks if len(ticks) == 8 and min(ticks) >= 0 else None
    except (OSError, ValueError):
        pass
    return None


def core_delta(before, after):
    if before and after:
        changes = tuple(b - a for a, b in zip(before, after, strict=True))
        if min(changes) >= 0:
            return sum(changes), changes[7]
    return ("",) * len(CORE_COLUMNS)


def cpu_stat_path(membership=Path("/proc/self/cgroup"), root=Path("/sys/fs/cgroup")):
    """Only use the current process's unified cgroup, when visible."""
    try:
        for line in membership.read_text().splitlines():
            path = line.removeprefix("0::/")
            if line != path and not path.startswith("/") and ".." not in Path(path).parts:
                return root / path / "cpu.stat"
    except OSError:
        pass
    return None


def cpu_stat(path):
    if path is None:
        return None
    try:
        data = dict(line.split() for line in path.read_text().splitlines())
        values = tuple(int(data[k]) for k in ("nr_periods", "nr_throttled", "throttled_usec"))
        return values if min(values) >= 0 else None
    except (OSError, KeyError, ValueError):
        return None


def cpu_delta(before, after):
    if before and after:
        delta = tuple(b - a for a, b in zip(before, after, strict=True))
        if min(delta) >= 0:
            return delta
    return ("",) * len(CPU_COLUMNS)


def save(path, columns, rows):
    with path.open("w", newline="", encoding="utf-8") as file:
        w = csv.writer(file)
        w.writerow(columns.split())
        w.writerows(rows)


def iter_rows(path):
    with path.open(encoding="utf-8-sig", newline="") as file:
        yield from csv.DictReader(file)


def read(path):
    return list(iter_rows(path))


def coverage_options(parser):
    coverage = parser.add_mutually_exclusive_group()
    coverage.add_argument("--require-full-corpus", action="store_true", default=True,
                          help="Require every manifest in both checked-in registries (default)")
    coverage.add_argument("--allow-partial", action="store_false", dest="require_full_corpus",
                          help="Permit missing downloads for local experiments and report every omission")


def digest(path):
    h = sha256()
    with Path(path).open("rb") as file:
        for block in iter(lambda: file.read(65536), b""):
            h.update(block)
    return h.hexdigest()


def capture_library(source, out, name):
    """Keep repeated loads independent of relinking in the original build directory."""
    snapshot = out / "libraries" / (name + ".so")
    snapshot.parent.mkdir(exist_ok=True)
    expected = digest(source)
    shutil.copyfile(source, snapshot)
    if digest(snapshot) != expected:
        raise ValueError(f"{source}: library changed while copying")
    return snapshot, expected


def build_runner(path, compiler, batch_ms=10, *, sampler=False, retry_batches=SAMPLES, frame_table=None,
                 manifest_batch=False):
    if not 1 <= batch_ms <= 100 or retry_batches not in RETRY_BATCHES:
        raise ValueError("Invalid batch duration or retry sample count")
    flags = (["-DMPD_CORPUS_SAMPLER", "-fno-optimize-sibling-calls",
              *(f"-Wl,--wrap={name}" for name in DRIVER_CALLS)] if sampler else [])
    if manifest_batch:
        flags.append("-DMPD_CORPUS_BATCH")
    if frame_table:
        if not sampler:
            raise ValueError("Frame rules are only valid for sampling")
        flags.append(f'-DMPD_FRAME_RULES="{frame_table.resolve()}"')
    subprocess.run([compiler, "-std=c23", "-Wall", "-Wextra", "-Werror", "-O3", *flags,
                    f"-I{NATIVE}", f"-I{NATIVE}/dash-c", f"-I{NATIVE}/hls-c",
                    "-D_GNU_SOURCE", "-DMPD_CORPUS_BENCH", f"-DMPD_BENCH_BATCH_NS={batch_ms * 1000000}",
                    f"-DMPD_RETRY_BATCHES={retry_batches}",
                    "-fPIE", "-pie", "-gline-tables-only",
                    CORPUS / "utf8-corpus.c", "-ldl", "-o", path], check=True)


def inputs(path, out, require_full):
    reference = read(CORPUS / "expected-content.csv") + read(CORPUS / "expected-historical-content.csv")
    expected = {r["fixture"]: r["content_fingerprint"] for r in reference}
    if not expected or len(expected) != len(reference):
        raise ValueError("Invalid manifest registry")
    catalog = {r["fixture"]: r for kind in ("dash", "hls") for r in read(CORPUS / f"historical-{kind}.csv")}
    rows = {}
    for line in path.read_text(encoding="utf-8-sig").splitlines():
        name, *files = line.split("\t")
        if (len(files) not in (1, 2) or not name.endswith((".mpd", ".m3u8")) or name in rows or
                name not in expected or any(not Path(p).is_file() for p in files)):
            raise ValueError(f"Unknown, missing or duplicate input {name!r}")
        history = catalog.get(name, {}).get("previous")
        if bool(history) != (len(files) == 2):
            raise ValueError(f"Unexpected history for {name}")
        hashes = tuple(map(digest, files))
        for key, value in zip([name, history][:len(files)], hashes, strict=True):
            if key in catalog and value != catalog[key]["sha256"]:
                raise ValueError(f"{name}: mismatched bytes for {key}")
        rows[name] = ((name, *files), hashes, expected[name])
    missing = expected.keys() - rows.keys()
    save(out / "manifest-coverage.csv", "fixture status input_sha256 history_sha256",
         ((name, "matched" if name in rows else "unselected",
           *([*rows[name][1], ""][:2] if name in rows else ("", ""))) for name in expected))
    if not rows or (require_full and missing):
        raise ValueError(f"Missing {len(missing)} of {len(expected)} manifests, see manifest-coverage.csv")
    if missing:
        print(f"Partial corpus, {len(rows)} of {len(expected)} inputs. See {out / 'manifest-coverage.csv'}", flush=True)
    return rows, {"matched": len(rows), "unselected": len(missing)}


def verify_inputs(rows, artifacts):
    for name, (entry, hashes, _) in rows.items():
        if tuple(map(digest, entry[1:])) != hashes:
            raise ValueError(f"{name}: input changed during measurement")
    for path, fingerprint in artifacts.items():
        if digest(path) != fingerprint:
            raise ValueError(f"{path}: artifact changed during measurement")


def url_records(path, manifests):
    # A fixture marker cannot collide with an empty URL or a URL spelling.
    found = []
    with path.open("rb") as file:
        while marker := file.read(4):
            if len(marker) != 4:
                raise ValueError("Truncated URL length")
            length, = struct.unpack("=i", marker)
            if length == -1:
                raw = file.read(4)
                if len(raw) != 4:
                    raise ValueError("Truncated URL fixture")
                size, = struct.unpack("=i", raw)
                if not 0 < size < 2048:
                    raise ValueError("Invalid URL fixture name length")
                name = file.read(size).decode()
                if len(name.encode()) != size:
                    raise ValueError("Truncated URL fixture name")
                found.append([name, 0, 0])
            else:
                if length < 0 or not found or len(file.read(length)) != length:
                    raise ValueError("Invalid URL data")
                found[-1][1] += 1
                found[-1][2] += length
    if [r[0] for r in found] != [name for name in manifests if name.endswith(".m3u8")]:
        raise ValueError("URL trace does not cover the HLS inputs in order")
    return found


def verify(runner, lib, fixtures, rows, out):
    out.mkdir(exist_ok=True)
    trace = out / "urls.bin"
    with (out / "content.csv").open("wb") as stream:
        subprocess.run([runner, lib, fixtures, "--memory-csv", out / "verify-memory.csv",
                        "--process-memory-csv", out / "verify-rss.csv"], check=True, stdout=stream,
                       env=dict(os.environ, MPD_CORPUS_URL_TRACE=str(trace)))
    result, documents = summary["read_results"](out / "content.csv")
    if list(documents) != list(rows):
        raise ValueError("Native verification skipped or reordered inputs")
    for r in result[1:]:
        if r[0] == "document":
            entry, _, expected = rows[r[1]]
            if (r[-2] != expected or int(r[3]) != Path(entry[1]).stat().st_size
                    or r[2] != ("DASH" if r[1].endswith(".mpd") else "HLS")):
                raise ValueError(f"{r[1]}: wrong content, input size or format")
    memory = summary["read_csv"](out / "verify-memory.csv", summary["MEMORY_FIELDS"])
    if [r["fixture"] for r in memory] != list(rows):
        raise ValueError("Verification memory coverage differs")
    urls = url_records(trace, rows)
    save(out / "hls-urls.csv", "fixture urls resolved_bytes", urls)
    return {"urls": sum(r[1] for r in urls), "resolved_bytes": sum(r[2] for r in urls),
            "sha256": digest(trace)}


def run(runner, lib, entry, action, boundary, storage, env=None):
    output = subprocess.check_output([runner, lib, "--bench", action, boundary, storage, *entry], text=True, env=env)
    return [line.split("\t") for line in output.splitlines()]


MEMORY = ("workload", "source", "workspace", "peak", "source_peak", "workspace_peak", "growth_calls",
          "peak_phase", "rss")


def measure_memory(runner, lib, rows, out, storage):
    results = {}
    for name, (entry, _, _) in rows.items():
        retained, peak, rss = run(runner, lib, entry, "memory", "snapshot", storage)
        if (retained[0], peak[0], rss[0]) != ("retained", "peak", "rss"):
            raise ValueError(f"{name}: incomplete parse memory")
        values = (retained[1], *map(int, retained[2:]), *map(int, peak[1:-1]), peak[-1], int(rss[1]))
        r = dict(zip(MEMORY, values, strict=True))
        if (min(r[k] for k in MEMORY if k not in ("workload", "peak_phase")) < 0
                or r["source"] > r["source_peak"] or r["workspace"] > r["workspace_peak"]
                or not max(r["source"] + r["workspace"], r["source_peak"], r["workspace_peak"]) <=
                r["peak"] <= r["source_peak"] + r["workspace_peak"] or not r["rss"] or not r["peak_phase"]):
            raise ValueError(f"{name}: inconsistent parse memory")
        results[name] = r
    save(out / (storage + "-memory.csv"), "fixture " + " ".join(MEMORY),
         ((name, *r.values()) for name, r in results.items()))
    return results


def measure(runner, lib, entry, action, boundary, storage, workload, batch_count=SAMPLES, *, env=None):
    data = run(runner, lib, entry, action, boundary, storage, env)
    return batch_result(data, entry[0], workload, action == "sample", batch_count)


def batch_result(data, name, workload, sampling, batch_count=SAMPLES):
    batches, pcs = data[:batch_count], data[batch_count:]
    if (batch_count not in RETRY_BATCHES or len(batches) != batch_count or any(r[:2] != ["batch", workload] for r in batches)
            or any(len(r) != 5 for r in batches) or len({r[2] for r in batches}) != 1
            or bool(pcs) != sampling
            or any(len(r) != 10 or r[0] != "pc" or not r[1] or not r[2] or int(r[3], 16) <= 0
                   or (r[4] and r[4] not in DRIVER_CALLS) or int(r[5], 16) < 0
                   or bool(r[4]) != bool(int(r[5], 16)) or r[6] not in ("", "driver", "parser")
                   or int(r[7], 16) < 0 or bool(r[6]) != bool(int(r[7], 16))
                   or (r[8] and r[8] not in HISTORY_APIS) or bool(r[8]) != (r[1] in HISTORY_PHASES)
                   or int(r[9], 16) < 0 or bool(r[8]) != bool(int(r[9], 16)) for r in pcs)
            or (sampling and sum(r[1] != "outside-batch" for r in pcs) < 32)):
        raise ValueError(f"{name}: invalid or mismatched workload")
    raw = [tuple(map(int, r[2:])) for r in batches]
    if any(len(r) != 3 or min(r) <= 0 for r in raw):
        raise ValueError(f"{name}: invalid batch clocks")
    elapsed, cpu = (median(r[i] / r[0] for r in raw) for i in (1, 2))
    return elapsed, cpu, raw, pcs
