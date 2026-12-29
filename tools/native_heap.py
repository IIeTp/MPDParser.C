"""Reconstruct tracked buffer lifetimes in a separate process and verify the measured peaks."""
from collections import Counter, defaultdict
import subprocess

from native_corpus import CORPUS, NATIVE, read, run, save
from native_lines import lookup


def build(path, cc):
    # Keep separate call sites even when the optimizer would merge their branch tails.
    subprocess.run([cc, "-std=c23", "-Wall", "-Wextra", "-Werror", "-O0", "-fno-inline",
                    "-fno-optimize-sibling-calls", "-finstrument-functions-after-inlining", "-gline-tables-only",
                    "-fPIE", "-pie", f"-I{NATIVE}", f"-I{NATIVE}/dash-c", f"-I{NATIVE}/hls-c",
                    "-D_GNU_SOURCE", "-DMPD_CORPUS_BENCH", CORPUS / "heap-trace.c", "-ldl", "-o", path], check=True)


MEDIA_BUFFERS = ("maps", "keys", "declarations", "text", "segment_urls", "segment_runs",
                 "part_urls", "part_runs", "history")
URL_FIELDS = 12


def packed_url(row, kind, count, size, header):
    """Split an owned URL column into disjoint header and body components."""
    if len(row) != URL_FIELDS:
        raise ValueError("Incomplete media URL layout")
    mode, index, alphabet = row[:3]
    period, base, literals, rules, table, body, ends, anchors, token = map(int, row[3:])
    tokens = token * count
    raw = body - ends - anchors - tokens
    affix = mode == "affix"
    width = {"fixed": 0, "cycle": 0, "end8": 1, "end16": 2, "end32": 4}.get(index)
    if (count < 1 or base < 1 or min(period, literals, rules, table, raw, token) < 0
            or base + literals + rules + table != header or header + body != size
            or width is None or ends != count * width
            or anchors != (4 * ((count + 31) // 32) if index == "end8" else 0)
            or (index == "fixed" and raw % count)
            or bool(table) != bool(period) or (index == "cycle" and not period)
            or (period and (index not in ("cycle", "fixed") or not affix))
            or mode not in ("affix", "numeric", "token", "reference")
            or bool(rules) == affix or (not affix and (raw or index != "fixed" or bool(token) == (mode == "numeric")))
            or alphabet not in ("none", "hex", "base64url") or (alphabet == "none") != (not token)
            or (alphabet == "base64url" and token % 3)):
        raise ValueError("Inconsistent media URL layout")
    return kind, mode, index, alphabet, period, count, size, base, literals, rules, table, ends, anchors, tokens, raw


def media_snapshot(row, active):
    """Match the snapshot to live arrays before the driver releases its workspace."""
    offset = 13 + 4 * len(MEDIA_BUFFERS)
    if len(row) < offset:
        raise ValueError("Incomplete media snapshot")
    _, reader, phase = row[:3]
    segments, parts, segment_urls, sh, part_urls, ph, segment_column, part_column, so, po = map(int, row[3:13])
    urls = segment_urls + part_urls
    if (min(segments, parts, segment_urls, part_urls, sh, ph, segment_column, part_column) < 0
            or sh > segment_urls or ph > part_urls or bool(sh) != bool(segment_urls) or bool(ph) != bool(part_urls)
            or (reader == "compact" and urls)
            or abs(so) != (urls + 1 if segment_column else 0)
            or po != (urls + segment_column + 1 if part_column else 0)):
        raise ValueError("Invalid media URL or row column layout")
    arrays = {}
    for i, name in enumerate(MEDIA_BUFFERS):
        pos = 13 + 4 * i
        address = int(row[pos], 16)
        width, capacity, used = map(int, row[pos+1:pos+4])
        if width <= 0 or not 0 <= used <= capacity or bool(capacity) != bool(address):
            raise ValueError(f"Invalid media capacity for {name}")
        if not capacity:
            continue
        event = active.get(address)
        if (not event or event["kind"] != "workspace" or event["bytes"] != capacity * width
                or "buffer" in event or (name == "text" and width != 1)):
            raise ValueError(f"Missing, mismatched or duplicate media allocation for {name}")
        event["buffer"] = name
        arrays[name] = (event, width, capacity, used)

    def count(name):
        return arrays[name][3] if name in arrays else 0

    layouts = []
    for name, n, packed, header in (("segment", segments, segment_urls, sh), ("part", parts, part_urls, ph)):
        entries = count(name + "_urls")
        runs = count(name + "_runs")
        if (entries not in (0, n) or (packed and entries) or runs > n or bool(n) != bool(runs)):
            raise ValueError(f"Invalid media {name} row buffers")
        if packed:
            layouts.append(packed_url(row[offset:offset+URL_FIELDS], name, n, packed, header))
            offset += URL_FIELDS
    if offset != len(row):
        raise ValueError("Unexpected media URL layout")
    other = count("text") - urls - segment_column - part_column
    if other < 0:
        raise ValueError("Reserved columns exceed media text")
    columns = (segments, parts, segment_urls, sh, part_urls, ph, segment_column if so < 0 else 0,
               segment_column if so > 0 else 0, part_column, other)
    return reader, phase, columns, arrays, layouts


def verify_snapshots(workload, layouts):
    expected = []
    if workload == "hls_compact_media":
        expected = [("compact", workload)]
    elif workload in ("hls_packed_media", "hls_packed_media_context"):
        expected = [("packed", workload)]
    elif workload == "hls_packed_delta":
        seeds = {("prepared", "hls-delta-seed"), ("prepared_context", "hls-delta-context-seed"),
                 ("packed", "hls-delta-buffered-seed")}
        if not layouts or layouts[0][:2] not in seeds:
            raise ValueError("Missing initial media snapshot")
        expected = [layouts[0][:2], ("packed", workload)]
    if [layout[:2] for layout in layouts] != expected:
        raise ValueError(f"Unexpected media snapshots for {workload}")


def replay(data, expected, layouts=None):
    """Keep distinct versions of a resized block, even when realloc returns the same address."""
    if len(data) < 3 or len(data[-2]) != 6 or data[-2][0] != "peak" or len(data[-1]) != 2 or data[-1][0] != "rss":
        raise ValueError("Incomplete memory trace")
    events, active = [], {}
    sizes, peaks = Counter(), Counter()
    total = calls = blocks = 0
    phase = "read-input"
    peak = ()
    retained = False
    if layouts is None:
        layouts = []
    for row in data[:-2]:
        if row and row[0] == "media":
            if retained:
                raise ValueError("Late media snapshot")
            layouts.append(media_snapshot(row, active))
            continue
        if row and row[0] == "retained":
            if (retained or len(row) != 4 or row[1] != expected["workload"]
                    or tuple(map(int, row[2:])) != (sizes["source"], sizes["workspace"])
                    or any(sizes[k] != expected[k] for k in ("source", "workspace"))):
                raise ValueError("Retained allocations disagree with the isolated parse")
            retained = True
            verify_snapshots(expected["workload"], layouts)
            for event in active.values():
                event["retained"] = 1
            continue
        if len(row) < 7 or row[0] != "heap" or not row[1] or row[2] not in ("source", "workspace"):
            raise ValueError("Invalid allocation event")
        kind = row[2]
        old, new, size = int(row[3], 16), int(row[4], 16), int(row[5])
        stack = tuple(None if pc == "external" else int(pc, 16) for pc in row[6:])
        if (min(old, new, size) < 0 or not (old or new) or not stack[-1]
                or any(pc is not None and pc <= 0 for pc in stack)):
            raise ValueError("Invalid allocation size, address or caller")
        previous = active.pop(old, None)
        if old and (not previous or previous["kind"] != kind):
            raise ValueError("Missing or incompatible prior allocation")
        if new in active:
            raise ValueError("Overlapping live blocks")
        if previous:
            block, before = previous["block"], previous["bytes"]
        else:
            blocks += 1
            block, before = blocks, 0
        if new:
            calls += 1
            operation = "resize" if old else "allocate"
        else:
            if before != size:
                raise ValueError("Release size differs from live block")
            size, operation = 0, "release"
        sizes[kind] += size - before
        peaks[kind] = max(peaks[kind], sizes[kind])
        event = dict(block=block, operation=operation, phase=row[1], kind=kind, previous_bytes=before,
                     bytes=size, source=sizes["source"], workspace=sizes["workspace"], at_peak=0,
                     retained=0, stack=stack)
        events.append(event)
        if new:
            active[new] = event
        if sizes.total() > total:
            total, phase = sizes.total(), row[1]
            peak = tuple(active.values())
    fields = ("peak", "source_peak", "workspace_peak", "growth_calls", "peak_phase")
    result = (total, peaks["source"], peaks["workspace"], calls, phase)
    if (active or not retained or sizes.total() or int(data[-1][1]) <= 0
            or result != (*map(int, data[-2][1:5]), data[-2][-1])
            or result != tuple(expected[k] for k in fields)):
        raise ValueError("Allocation lifetimes disagree with isolated memory measurements")
    for event in peak:
        event["at_peak"] = 1
    if sum(r["bytes"] for r in peak) != total:
        raise ValueError("Peak owners do not account for the complete peak")
    return events


EVENT_FIELDS = "block operation phase kind previous_bytes bytes source workspace at_peak retained".split()
SITE_FIELDS = "allocations resizes requested_bytes added_bytes removed_bytes peak_bytes retained_bytes".split()


def write_media(out, layouts):
    snapshots, buffers, urls = [], [], []
    for key, items in layouts.items():
        for i, (reader, phase, columns, arrays, owned) in enumerate(items, 1):
            prefix = (*key, i, reader, phase)
            urls.extend((*prefix, *row) for row in owned)
            capacity = used = 0
            for name, (event, width, slots, count) in arrays.items():
                capacity += event["bytes"]
                used += width * count
                buffers.append((*prefix, name, event["block"], width, slots, count, event["bytes"], width * count,
                                width * (slots - count), event["at_peak"], event["retained"]))
            snapshots.append((*prefix, *columns, capacity, used, capacity - used))
    fields = "fixture storage snapshot reader phase "
    save(out / "hls-storage.csv", fields + "segments parts segment_url_bytes segment_header_bytes part_url_bytes "
         "part_header_bytes segment_range_bytes segment_duration_bytes part_duration_bytes other_text_bytes "
         "capacity_bytes used_bytes spare_bytes", snapshots)
    save(out / "hls-buffers.csv", fields + "buffer block width capacity used capacity_bytes used_bytes spare_bytes "
         "at_peak retained", buffers)
    save(out / "hls-url-storage.csv", fields + "kind mode index alphabet period rows total_bytes struct_bytes "
         "literal_bytes rule_bytes period_bytes end_bytes anchor_bytes token_bytes raw_bytes", urls)
    return dict(hls_snapshots=len(snapshots), hls_buffers=len(buffers), hls_url_layouts=len(urls))


def check_packed_urls(out, packed):
    """Compare URL storage from Release with independent row and token counters."""
    expected, actual = Counter(), Counter()

    def copies(row):
        name, storage, phase = row["fixture"], row["storage"], row["phase"]
        yield name, storage, phase
        if storage == "ordinary" and name not in packed:
            yield name, "packed", phase

    for row in read(out / "hls-live-rows.csv"):
        for key in copies(row):
            for mode in ("affix", "token", "reference"):
                expected[key, row["kind"], mode] += int(row[mode])
            expected[key, row["kind"], "numeric"] += int(row["recipe"]) + int(row["numeric_url"])
    for row in read(out / "hls-url-tokens.csv"):
        if row["action"] == "write":
            for key in copies(row):
                expected[key, row["alphabet"], "rows"] += int(row["accepted"])
                expected[key, row["alphabet"], "bytes"] += int(row["stored_bytes"])
    for row in read(out / "hls-url-storage.csv"):
        key = row["fixture"], row["storage"], row["phase"]
        actual[key, row["kind"], row["mode"]] += int(row["rows"])
        if row["alphabet"] != "none":
            actual[key, row["alphabet"], "rows"] += int(row["rows"])
            actual[key, row["alphabet"], "bytes"] += int(row["token_bytes"])
    if expected != actual:
        key = next(iter((expected - actual) or (actual - expected)))
        raise ValueError(f"{key}: packed URL storage disagrees with counted rows or token writes")


def check_media_rows(out, packed):
    """Reconcile the Release snapshots with independently counted row decisions."""
    expected, actual = Counter(), Counter()
    for row in read(out / "hls-live-rows.csv"):
        key = row["fixture"], row["storage"], row["phase"], row["kind"]
        for field in ("accepted", "ordinary", "duration", "range"):
            expected[key, field] += int(row[field])
    for row in read(out / "hls-storage.csv"):
        name, storage = row["fixture"], row["storage"]
        # A shared workload has a single counting pass and two memory profiles.
        counted = "ordinary" if name not in packed else storage
        for kind in ("segment", "part"):
            key = name, storage, row["phase"], kind
            n = int(row[kind + "s"])
            actual[key, "accepted"] += n
            if not int(row[kind + "_url_bytes"]):
                actual[key, "ordinary"] += n
            if int(row[kind + "_duration_bytes"]):
                actual[key, "duration"] += n
            if kind == "segment" and int(row["segment_range_bytes"]):
                actual[key, "range"] += n
            if storage != counted:
                for field in ("accepted", "ordinary", "duration", "range"):
                    expected[key, field] = expected[(name, counted, row["phase"], kind), field]
    if expected != actual:
        key = next(iter((expected - actual) or (actual - expected)))
        raise ValueError(f"{key}: media snapshot disagrees with counted rows")


def write(out, profiles, frames, layouts=None):
    """Attribute array allocations to the caller requesting the array. Preserve every driver frame."""
    rows = []
    sites = defaultdict(Counter)
    for key, events in profiles.items():
        for i, event in enumerate(events, 1):
            stack = event["stack"]
            for pc in stack:
                if pc is not None and (pc not in frames or not all(frames[pc])):
                    raise ValueError(f"{key}: missing heap call site at {pc:#x}")
            names = [frames[pc][0] if pc is not None else "[external]" for pc in stack]
            owner = -2 if names[-1] == "array_malloc" else -1
            if len(stack) < -owner or stack[owner] is None:
                raise ValueError("Missing allocation requester")
            site = frames[stack[owner]][1]
            path = " > ".join(names)
            calls = " ".join(hex(pc) if pc is not None else "-" for pc in stack)
            rows.append((*key, i, *(event[k] for k in EVENT_FIELDS), names[owner], site, path, calls))
            if event["operation"] == "release":
                continue
            if layouts is not None and (names[owner] == "media_test_workspace") != ("buffer" in event):
                raise ValueError(f"{key}: media buffer disagrees with its allocation site")
            size, old = event["bytes"], event["previous_bytes"]
            counts = sites[*key, event["phase"], event["kind"], names[owner], site, path, calls]
            counts["allocations" if event["operation"] == "allocate" else "resizes"] += 1
            counts["requested_bytes"] += size
            counts["added_bytes"] += max(0, size - old)
            counts["removed_bytes"] += max(0, old - size)
            counts["peak_bytes"] += size * event["at_peak"]
            counts["retained_bytes"] += size * event["retained"]
    save(out / "heap-events.csv", "fixture storage event " + " ".join(EVENT_FIELDS) + " owner site path callers", rows)
    save(out / "heap-sites.csv", "fixture storage phase kind owner site path callers " + " ".join(SITE_FIELDS),
         ((*key, *(c[name] for name in SITE_FIELDS)) for key, c in sorted(sites.items())))
    save(out / "heap-frames.csv", "caller function site", ((hex(pc), *frame) for pc, frame in sorted(frames.items())))
    media = write_media(out, layouts) if layouts is not None else {}
    return dict(heap_profiles=len(profiles), heap_events=len(rows), heap_sites=len(sites), **media)


def collect(out, runner, library, inputs, memory):
    profiles, layouts = {}, {}
    addresses = set()
    for storage, records in memory.items():
        for name, (entry, _, _) in inputs.items():
            data = run(runner, library, entry, "memory", "snapshot", storage)
            try:
                layouts[name, storage] = []
                events = replay(data, records[name], layouts[name, storage])
            except ValueError as exc:
                raise ValueError(f"{name}, {storage}: {exc}") from exc
            profiles[name, storage] = events
            addresses.update(pc for r in events for pc in r["stack"] if pc is not None)
    frames = {}
    for pc, trace in lookup(runner, sorted(addresses)).items():
        if len(trace) != 1:
            raise ValueError(f"Unexpected inline frames in heap trace at {pc:#x}")
        frames[pc] = trace[0]
    return write(out, profiles, frames, layouts)
