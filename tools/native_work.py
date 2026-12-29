"""Call edges and byte accounting for an independent, single-pass counting build."""
from collections import Counter, defaultdict
import csv
from math import fsum, isclose
from pathlib import Path
import subprocess

from native_corpus import CORPUS, HISTORY_APIS, HISTORY_PHASES, NATIVE, digest, iter_rows, read, run, save
from native_layout import function_lookup, inventory
from native_lines import functions, lookup
from native_callers import caller_report


def build(out, cc, jobs):
    # The counting library is never used for a timing or RSS measurement.
    flags = "-O3 -DNDEBUG -gline-tables-only -fno-optimize-sibling-calls -DMPD_CORPUS_WORK"
    out.mkdir(parents=True, exist_ok=True)
    wrappers = out / "transfers.o"
    link = "-Wl,--wrap=memcpy,--wrap=memmove,--wrap=memset"
    subprocess.run([cc, "-std=c23", "-Wall", "-Wextra", "-Werror", "-fPIC", "-O3", "-c",
                    CORPUS / "corpus-transfers.c", "-o", wrappers], check=True)
    subprocess.run(["cmake", "-S", NATIVE, "-B", out, f"-DCMAKE_C_COMPILER={cc}", "-DCMAKE_BUILD_TYPE=Release",
                    f"-DCMAKE_SHARED_LINKER_FLAGS={link} transfers.o",
                    f"-DCMAKE_C_FLAGS_RELEASE={flags} -finstrument-functions-after-inlining"], check=True)
    subprocess.run(["cmake", "--build", out, "--parallel", str(jobs), "--target", "mpdparser_c"], check=True)
    runner = out / "counter"
    subprocess.run([cc, "-std=c23", "-Wall", "-Wextra", "-Werror", *flags.split(),
                    f"-I{NATIVE}", f"-I{NATIVE}/dash-c", f"-I{NATIVE}/hls-c",
                    "-D_GNU_SOURCE", "-DMPD_CORPUS_BENCH", "-fPIE", "-pie",
                    "-Wl,--export-dynamic-symbol=mpd_corpus_work", "-Wl,--export-dynamic-symbol=__cyg_profile_func_enter",
                    "-Wl,--export-dynamic-symbol=__cyg_profile_func_exit",
                    "-Wl,--export-dynamic-symbol=mpd_corpus_transfer", link, wrappers,
                    CORPUS / "utf8-corpus.c", "-ldl", "-o", runner], check=True)
    return runner, out / "libmpdparser_c.so"


def verify_release(library, out, cc, jobs):
    """Prevent measurements of another revision from being attached to the current source."""
    subprocess.run(["cmake", "-S", NATIVE, "-B", out, f"-DCMAKE_C_COMPILER={cc}",
                    "-DCMAKE_BUILD_TYPE=Release"], check=True)
    subprocess.run(["cmake", "--build", out, "--parallel", str(jobs), "--target", "mpdparser_c"], check=True)
    if digest(out / "libmpdparser_c.so") != digest(library):
        raise ValueError("The Release library differs from the current sources. Rebuild or use --no-work.")


def collect(out, runner, library, rows, packed, boundary="snapshot"):
    filename = {"snapshot": "work-raw.csv", "prepared": "prepared-work-raw.csv"}[boundary]
    with (out / filename).open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow("fixture storage phase operation module pc target address id parent_id count bytes".split())
        for storage in ("ordinary", "packed"):
            for name, (entry, _, _) in rows.items():
                if storage == "packed" and name not in packed:
                    continue
                events = run(runner, library, entry, "work", boundary, storage)
                if (any(len(row) != 11 or row[0] != "work" or int(row[-2]) <= 0 or int(row[-1]) < 0
                        for row in events) or not any(row[2] == "call" for row in events)):
                    raise ValueError(f"{name}: invalid or missing call counters")
                writer.writerows((name, storage, *row[1:]) for row in events)


def call_paths(records):
    """IDs belong to a single manifest and storage process, including recursive calls."""
    index = {}
    for r in records:
        key = r["fixture"], r["storage"], int(r["id"])
        if key in index or key[2] <= 0:
            raise ValueError(f"Duplicate or invalid work identifier {key}")
        index[key] = r
    for r in records:
        path, seen = [], set()
        parent = int(r["parent_id"])
        while parent:
            above = index.get((r["fixture"], r["storage"], parent))
            if not above or above["operation"] != "call" or above["phase"] != r["phase"] or parent in seen:
                raise ValueError(f"Invalid call path for {r['fixture']} at {parent}")
            path.append(above)
            seen.add(parent)
            parent = int(above["parent_id"])
        yield r, path[::-1]


def variable_scans(out, rows):
    """Reconstruct the driver's case-sensitive HLS dispatch from the original manifest bytes."""
    media = ("hls_compact_media", "hls_packed_media", "hls_packed_media_context")
    workloads = {(r["fixture"], r["storage"]): r["workload"] for r in read(out / "timing.csv")
                 if r["boundary"] == "snapshot" and r["workload"] in media}
    scans, samples = defaultdict(Counter), defaultdict(Counter)
    counters = ("first", "second", "miss", "searches", "consumed_bytes", "loaded_bytes")
    for r in read(out / "delimiter-search.csv"):
        if r["phase"] == "hls-variable-scan":
            if "uses_hls_variables" not in (r["owner"], r["caller"]):
                raise ValueError(f"{r['fixture']}: unknown variable scan owner")
            scans[r["fixture"], r["storage"]].update({k: int(r[k]) for k in counters})
    for r in read(out / "owners.csv"):
        if r["phase"] == "hls-variable-scan":
            if r["boundary"] != "snapshot":
                raise ValueError(f"{r['fixture']}: unexpected prepared variable scan")
            samples[r["fixture"], r["storage"]].update(samples=int(r["samples"]), ns=float(r["estimated_ns"]))
    if scans.keys() != workloads.keys() or not samples.keys() <= workloads.keys():
        raise ValueError("Incomplete variable scan coverage")
    totals, records = Counter(), []
    for key, workload in sorted(workloads.items()):
        src = Path(rows[key[0]][0][1]).read_bytes()
        positions = [(i, name) for marker, name in ((b"#EXT-X-DEFINE:", "definitions"), (b"{$", "references"))
                     if (i := src.find(marker)) != -1]
        # The delimiter counter stops after the marker's first byte, even on a full tag match.
        stop, decision = min(positions, default=(None, "absent"))
        consumed = stop + 1 if stop is not None else len(src)
        hashes, braces = (src.count(mark, 0, consumed) for mark in (b"#", b"{"))
        n = scans[key]
        missed = int(not positions)
        if (bool(positions) != (workload == "hls_packed_media_context") or n["first"] != hashes or n["second"] != braces
                or n["miss"] != missed or n["searches"] != hashes + braces + missed
                or n["consumed_bytes"] != consumed or n["loaded_bytes"] < consumed):
            raise ValueError(f"{key}: variable scan differs from input")
        observed = samples[key]
        totals[decision] += 1
        totals.update(searches=n["searches"], consumed_bytes=consumed, samples=observed["samples"])
        records.append((*key, workload, decision, stop, len(src), hashes, braces, n["searches"],
                        consumed, n["loaded_bytes"], observed["samples"], round(observed["ns"], 4)))
    save(out / "hls-variable-scans.csv", "fixture storage workload decision marker_offset input_bytes "
         "hashes braces searches consumed_bytes loaded_bytes samples estimated_ns", records)
    return totals


def check_coverage(out, rows, packed):
    """Every selected workload needs its own call trace and the right history dependency."""
    expected = {(name, "ordinary") for name in rows} | {(name, "packed") for name in packed}
    histories = {(name, mode) for name, mode in expected if len(rows[name][0]) == 3}
    for filename, required in (("calls", expected), ("work", expected), ("history-reads", histories)):
        seen = {(r["fixture"], r["storage"]) for r in read(out / (filename + ".csv"))}
        if seen != required:
            raise ValueError(f"{filename} coverage differs for {sorted(seen ^ required)}")
    return {"workloads": len(expected), "histories": len(histories)}


def check_prepared(out, memory, packed):
    """Prove that the prepared pass is exactly the parse phase of the full trace."""
    if not memory.get("ordinary") or not packed <= memory.get("packed", {}).keys():
        raise ValueError("Missing prepared memory results")
    workloads = {(name, mode): row["workload"] for mode, fixtures in memory.items()
                 for name, row in fixtures.items() if mode == "ordinary" or name in packed}

    def fingerprint(r):
        return r["module"], r["pc"], r["target"], r["address"]

    def index(filename, prepared):
        selected = defaultdict(Counter)
        totals = defaultdict(Counter)
        for r, parents in call_paths(read(out / filename)):
            key = r["fixture"], r["storage"]
            if key not in workloads:
                raise ValueError(f"{key}: unexpected workload in {filename}")
            if r["phase"] != workloads[key]:
                if prepared:
                    raise ValueError(f"{key}: unexpected prepared phase {r['phase']}")
                continue
            # The counter table assigns different IDs in each process.
            # Keep all call sites and object offsets including the root.
            chain = tuple(map(fingerprint, parents))
            count, size = int(r["count"]), int(r["bytes"])
            selected[key][chain, fingerprint(r), r["operation"], count, size] += 1
            t = totals[key]
            t["calls" if r["operation"] == "call" else "operations"] += count
            if r["operation"].startswith("transfer."):
                t["transfer_bytes"] += size
        if selected.keys() != workloads.keys() or any(not t["calls"] for t in totals.values()):
            raise ValueError(f"Incomplete prepared coverage in {filename}")
        return selected, totals

    snapshot, totals = index("work-raw.csv", False)
    parse, _ = index("prepared-work-raw.csv", True)
    report = []
    for key, workload in workloads.items():
        if snapshot[key] != parse[key]:
            raise ValueError(f"{key}: prepared counters differ from the snapshot parse")
        t = totals[key]
        report.append((*key, workload, parse[key].total(), t["calls"], t["operations"], t["transfer_bytes"]))
    save(out / "prepared-coverage.csv", "fixture storage workload sites calls operations transfer_bytes", report)
    return workloads


def dash_sizing(out, rows):
    """Reconcile the stages reached by each successful DASH workspace preparation."""
    data = defaultdict(Counter)
    for r in read(out / "calls.csv"):
        if r["phase"] in ("dash-read", "dash-count-tokens"):
            data[r["fixture"], r["storage"]][r["phase"], r["callee"]] += int(r["calls"])
    expected = {(name, "ordinary") for name in rows if name.endswith(".mpd")}
    if data.keys() != expected:
        raise ValueError("DASH sizing coverage differs from the workload list")
    for r in read(out / "utf8-validation.csv"):
        if r["kind"] != "xml" or r["phase"] != "dash-read":
            continue
        key = r["fixture"], r["storage"]
        if key not in expected:
            raise ValueError("Unexpected XML validation during DASH sizing")
        for field in ("calls", "input_bytes", "remaining_bytes"):
            data[key][field] += int(r[field])

    report = []
    for (name, storage), counts in sorted(data.items()):
        length = Path(rows[name][0][1]).stat().st_size
        attempts, names, catalog = (counts["dash-read", f] for f in
                                    ("mpd_dash_read_utf8", "dash_resolve_document_xml_names", "dash_catalog_document"))
        chunks = counts["dash-count-tokens", "mpd_scan_dash_xml_utf8_resume"]
        if attempts < 1 or names > attempts or catalog > 1 or (chunks and attempts < 2):
            raise ValueError(f"{name}: inconsistent DASH sizing stages")
        # A completed read reaches the catalog exactly once. Earlier capacity
        # exits are distinguishable only if both internal calls survived inlining.
        if names and catalog:
            before_names, before_catalog, unassigned = attempts - names, names - catalog, 0
        else:
            before_names, before_catalog, unassigned = 0, 0, attempts - 1
        report.append((name, storage, length, attempts, attempts - 1, (attempts - 1) * length,
                       before_names, before_catalog, unassigned, chunks, counts["calls"],
                       counts["input_bytes"], counts["input_bytes"] - counts["remaining_bytes"]))
    save(out / "dash-sizing.csv", "fixture storage input_bytes attempts retries resubmitted_bytes "
         "before_names before_catalog unassigned count_chunks xml_calls xml_input_bytes xml_consumed_bytes", report)
    return {"dash_retries": sum(r[4] for r in report), "dash_resubmitted_bytes": sum(r[5] for r in report),
            "dash_unassigned_retries": sum(r[8] for r in report)}


def trace(out, library):
    records = read(out / "work-raw.csv")
    sites = defaultdict(set)
    for r in records:
        sites[r["module"]].add(int(r["pc"], 16))
    symbols = {module: lookup(module, sorted(addresses)) for module, addresses in sites.items()}
    names = functions(library)
    calls, work = [], []
    def frames(row):
        return symbols[row["module"]][int(row["pc"], 16)]

    def callee(row):
        target = int(row["address"], 16)
        if row["target"] != str(library) or target not in names or int(row["bytes"]):
            raise ValueError(f"Unknown call edge {row}")
        return names[target][0]

    for r, parents in call_paths(records):
        stack = frames(r)
        leaf, site = stack[0]
        owner = stack[-1][0]
        key = (r["fixture"], r["storage"], r["phase"], r["module"], r["pc"], owner, leaf, site)
        path = [frames(parents[0])[-1][0] if parents else owner, *map(callee, parents)]
        if r["operation"] == "call":
            target = callee(r)
            calls.append((*key, target, r["count"], r["id"], r["parent_id"], " > ".join([*path, target])))
        else:
            parent = frames(parents[-1])[0] if parents else ("", "")
            caller, where = stack[1] if len(stack) > 1 else parent
            work.append((*key, caller, where, *parent, r["operation"], r["count"], r["bytes"],
                         r["parent_id"], " > ".join(path)))
    fields = "fixture storage phase module pc owner function site "
    save(out / "calls.csv", fields + "callee calls id parent_id path", sorted(calls))
    save(out / "work.csv", fields + "caller call_site outer_caller outer_site operation count bytes parent_id path",
         sorted(work))
    return len(calls), len(work)


def counted_paths(out, library, entries, contexts=None):
    """Keep distinct call chains even if two local functions share a name."""
    starts = {pc: key for key, (pc, _) in entries.items()}
    raw = [r for r in read(out / "work-raw.csv") if r["operation"] == "call"]

    def key(r):
        return r["fixture"], r["storage"], r["id"]

    calls = read(out / "calls.csv")
    edges = {key(r): r for r in calls}
    if len(calls) != len(edges) or len(raw) != len(calls):
        raise ValueError("Missing or repeated counted calls")
    paths, inlined = defaultdict(list), defaultdict(list)
    sites = lookup(library, sorted({int(r["pc"], 16) for r in raw if r["module"] == str(library)}))
    for r, parents in call_paths(raw):
        edge = edges.get(key(r))
        target = starts.get(int(r["address"], 16))
        if (not edge or not target or r["target"] != str(library) or edge["callee"] != target[1]
                or edge["calls"] != r["count"] or any(edge[f] != r[f] for f in ("phase", "pc", "parent_id"))):
            raise ValueError("Counted edge differs from the original call")
        root = edges[key(parents[0] if parents else r)]["owner"]
        chain = tuple(starts[int(p["address"], 16)] for p in parents) + (target,)
        if edge["path"].split(" > ") != [root, *(name for unit, name in chain)]:
            raise ValueError("Counted call path differs from its parents")
        paths[r["fixture"], r["storage"], r["phase"], *target].append(((root, chain), edge))
        if not parents:
            if contexts is not None:
                contexts[key(r)] = ("0", ())
            continue
        # A call made by an inlined function identifies a location inside it.
        # The number of outgoing calls cannot measure entries into the inline.
        pc = int(r["pc"], 16)
        frames = sites.get(pc, [])
        caller = chain[-2]
        start, code = entries[caller]
        if (r["module"] != str(library) or not start <= pc < start + len(code) or not frames
                or frames[-1][0] != caller[1] or frames[0][0] != edge["function"]):
            raise ValueError("Counted caller differs from its parent or inline frames")
        if contexts is not None:
            contexts[key(r)] = (r["parent_id"], tuple((caller[0], name, site) for name, site in reversed(frames)))
        nested = chain[:-1]
        for name, site in reversed(frames[:-1]):
            if not name:
                break
            nested += ((caller[0], name),)
            if not site:
                continue
            inlined[r["fixture"], r["storage"], r["phase"], caller[0], name].append(
                ((root, nested), edge["id"]))
    return paths, inlined


def owner_paths(out, module, release, counted, paths, inlined, prepared=None):
    """Link samples to compatible counted paths, without distributing time over alternatives."""
    boundary = "snapshot" if prepared is None else "prepared"
    lookup = function_lookup(release)
    totals, records = defaultdict(Counter), defaultdict(list)
    samples = Counter()
    for i, row in enumerate(read(out / "owners.csv"), 1):
        if int(row["record"]) != i:
            raise ValueError("Out-of-order owner record")
        if row["boundary"] != boundary:
            continue
        if prepared is not None and prepared.get((row["fixture"], row["storage"])) != row["phase"]:
            raise ValueError(f"{i}: sampled phase differs from the prepared parse")
        unit = ""
        if row["owner_module"] == str(module) and row["evidence"] in ("instruction", "transfer_call"):
            unit = lookup(int(row["owner_pc"], 16), row["owner"])
        key = row["fixture"], row["storage"], row["phase"], unit, row["owner"]
        n = int(row["samples"])
        samples[key[:2]] += n
        totals[key]["n"] += n
        totals[key]["ns"] += float(row["estimated_ns"])
        records[key].append(row["record"])
    expected = {}
    for r in read(out / "timing.csv"):
        if r["boundary"] != boundary:
            continue
        key = r["fixture"], r["storage"]
        if key in expected or (prepared is not None and r["workload"] != prepared.get(key)):
            raise ValueError(f"{key}: invalid {boundary} timing record")
        expected[key] = int(r["samples"])
    if not expected or samples != expected or (prepared is not None and expected.keys() != prepared.keys()):
        raise ValueError(f"{boundary} sample totals differ from counted path report")
    statuses, report = Counter(), []
    for key, weights in totals.items():
        hits = paths.get(key, [])
        inline = inlined.get(key, [])
        chains = len({chain for chain, edge in hits}) + len({chain for chain, i in inline})
        if not key[3]:
            status = "outside_parser"
        elif hits and inline:
            status = "mixed_paths"
        elif inline:
            status = "inline_path" if chains == 1 else "multiple_inline_paths"
        elif key[3:] not in counted:
            status = "no_counted_symbol"
        elif not hits:
            status = "no_counted_call"
        elif chains > 1:
            status = "multiple_paths"
        else:
            status = "single_edge" if len(hits) == 1 else "same_path"
        statuses[status] += weights["n"]
        path = ""
        if chains == 1:
            root, chain = (hits or inline)[0][0]
            path = " > ".join([root, *(name for unit, name in chain)])
        report.append((*key, status, " ".join(records[key]), " ".join(e["id"] for _, e in hits),
                       " ".join(dict.fromkeys(i for _, i in inline)),
                       sum(int(e["calls"]) for _, e in hits) if hits else "", chains, path,
                       weights["n"], round(weights["ns"], 4)))
    filename = "owner-paths.csv" if prepared is None else "prepared-owner-paths.csv"
    save(out / filename, "fixture storage phase object owner status records call_ids inline_call_ids calls paths "
         "counted_path samples estimated_ns", sorted(report, key=lambda row: -row[-1]))
    return statuses


def link_paths(out, module, counter, lines, prepared):
    build = out / "release/libmpdparser_c.so"
    if digest(build) != digest(module):
        raise ValueError("Sampled library differs from the Release build")
    release, objects = inventory(build)
    counted, units = inventory(counter, counted=True)
    if set(units) != set(objects) | {"transfers.o"}:
        raise ValueError("The Release and counting builds use different translation units")
    contexts = {}
    paths, inlined = counted_paths(out, counter, counted, contexts)
    status = owner_paths(out, module, release, counted, paths, inlined)
    parse = owner_paths(out, module, release, counted, paths, inlined, prepared)
    callers = caller_report(out, module, lines, release, paths, inlined, contexts, prepared)
    return dict(snapshot_paths=status, prepared_paths=parse, parser_callers=callers,
                transfer_source_costs=transfer_source_costs(out, prepared, counter, counted),
                equality_unit_costs=equality_unit_costs(out, prepared, paths))


TRANSFER_SIZES = {"empty": (0, 0), "small": (1, 15), "medium": (16, 63), "large": (64, 255), "bulk": (256, None)}


def transfer_sizes(out, sites):
    """Reconcile size classes with independent totals for the same instruction and path."""
    data, sizes = [], Counter()
    calls = empty = 0
    for key, counts in sorted(sites.items()):
        operations = counts.keys() & {"memcpy", "memmove", "memset"}
        if len(operations) != 1:
            raise ValueError(f"{key}: missing or ambiguous transfer size totals")
        op, = operations
        n, size = counts[op], counts[op + "_bytes"]
        if n != sum(counts[c] for c in TRANSFER_SIZES) or size != sum(counts[c + "_bytes"] for c in TRANSFER_SIZES):
            raise ValueError(f"{key}: transfer size totals differ")
        for name, (low, high) in TRANSFER_SIZES.items():
            total = counts[name + "_bytes"]
            if total < low * counts[name] or (high is not None and total > high * counts[name]):
                raise ValueError(f"{key}: invalid transfer size in {name}")
        data.append((*key[:-2], op, n, size, *key[-2:], *(v for c in TRANSFER_SIZES
                                                           for v in (counts[c], counts[c + "_bytes"]))))
        sizes[op] += size
        calls += n
        empty += counts["empty"]
    columns = " ".join(f"{c} {c}_bytes" for c in TRANSFER_SIZES)
    save(out / "transfers.csv", "fixture storage phase owner function caller module pc site call_site operation "
         "calls bytes parent_id path " + columns, data)
    return dict(transfer_bytes=sizes, transfer_calls=calls, empty_transfers=empty)


def affix_row(key, counts):
    """Reconcile both operands by counting positions in one string per scan."""
    def size(name):
        return counts[name + "_bytes"]

    calls = counts["empty"] + counts["short"] + counts["long"]
    limit = size("short") + size("long")
    matched = size("equal") + size("block_diff") + size("tail_diff")
    different = counts["block_diff"] + counts["tail_diff"]
    loaded = size("vector") + size("tail")
    if (not calls or size("empty") or counts["empty"] > counts["equal"]
            or not counts["short"] <= size("short") <= 15 * counts["short"]
            or size("long") < 16 * counts["long"] or counts["unused"] != calls
            or calls != counts["equal"] + different or counts["tail"] + counts["block_diff"] != calls
            or counts["block_diff"] != counts["ahead"] or size("ahead") > 15 * counts["ahead"]
            or counts["block_diff"] > min(counts["vector"], counts["long"])
            or size("tail") < counts["tail_diff"] or size("equal") < counts["equal"] - counts["empty"]
            or (counts["vector"] and (size("tail") > 15 * counts["tail"] or counts["vector"] < counts["long"]))
            or loaded != matched + different + size("ahead") or limit != loaded + size("unused")):
        raise ValueError(f"{key}: incomplete affix scan")
    return (*key, calls, limit, counts["empty"], counts["short"], counts["long"], counts["equal"],
            counts["block_diff"], counts["tail_diff"], matched, counts["vector"], size("tail"), loaded,
            size("ahead"), size("unused"))


def cache_row(key, counts):
    """Reconcile the four-slot URL cache with independent byte comparisons."""
    def size(name):
        return counts[name + "_bytes"]

    probes = size("hit") + size("miss")
    compares = counts["short"] + counts["long"]
    regions = ("first", "middle", "last")
    different = sum(counts[name] for name in regions)
    compared = size("short") + size("long")
    min_prefix = 8 * counts["middle"] + max(8 * counts["last"], size("last") - 8 * counts["last"])
    max_prefix = (min(7 * counts["first"], size("first") - counts["first"])
                  + size("middle") - 9 * counts["middle"] + size("last") - counts["last"])
    if (not counts["lookup"] or counts["lookup"] != counts["hit"] + counts["miss"]
            or not counts["hit"] <= size("hit") <= 4 * counts["hit"]
            or not probes <= size("lookup") <= size("miss") + 4 * counts["hit"]
            or size("miss") > 4 * counts["miss"] or size("length")
            or probes != counts["length"] + counts["pointer"] + compares
            or counts["hit"] != counts["pointer"] + counts["equal"]
            or compares != counts["equal"] + different or counts["prefix"] != different
            or not counts["short"] <= size("short") <= 15 * counts["short"]
            or size("long") < 16 * counts["long"] or size("middle") < 17 * counts["middle"]
            or size("last") < 9 * counts["last"]
            or any(size(name) < counts[name] for name in ("pointer", "equal", "first"))
            or compared != size("equal") + sum(size(name) for name in regions)
            or not min_prefix <= size("prefix") <= max_prefix):
        raise ValueError(f"{key}: incomplete URL cache lookup")
    return (*key, counts["lookup"], counts["hit"], counts["miss"], size("lookup"), probes,
            counts["length"], counts["pointer"], compares, compared, counts["short"], counts["long"],
            counts["equal"], size("equal"), different, size("prefix"), *(counts[name] for name in regions))


def value_row(key, counts):
    def size(name):
        return counts[name + "_bytes"]

    processed = sum(size(k) for k in ("ascii", "prefix", "entity", "plain", "other"))
    scalars = counts["entity"] + counts["plain"] + counts["other"]
    if (not counts["input"] or counts["input"] != counts["done"] + counts["invalid"] + counts["full"]
            or size("input") != processed + size("invalid") + size("full")
            or counts["vector"] != counts["ascii"] + counts["prefix"] or size("ascii") != 16 * counts["ascii"]
            or size("prefix") > 15 * counts["prefix"] or counts["prefix"] > scalars + counts["invalid"]
            or size("plain") != counts["plain"] or size("entity") < 4 * counts["entity"]
            or not counts["other"] <= size("other") <= 4 * counts["other"]
            or size("invalid") < counts["invalid"] or size("done") > processed
            or (counts["full"] and (key[-1] == "value" or counts["full"] > scalars))):
        raise ValueError(f"{key}: incomplete XML value scan")
    return (*key, counts["input"], size("input"), counts["vector"], size("ascii"), counts["prefix"],
            size("prefix"), scalars, counts["plain"], counts["entity"], size("entity"), counts["other"],
            size("other"), counts["invalid"], size("invalid"), counts["full"], size("full"),
            counts["done"], size("done"))


def entity_spans(key, counts):
    """Partition consumed XML bytes around successful character and entity references."""
    def size(name):
        return counts[name + "_bytes"]

    kinds = ("amp", "angle", "quote", "decimal", "hex")
    spans = ("before", "between", "after", "literal")
    consumed = size("input") - size("invalid") - size("full")
    if (counts["input"] != counts["literal"] + counts["before"]
            or counts["before"] != counts["after"]
            or counts["entity"] != counts["before"] + counts["between"]
            or bool(counts["entity"]) != bool(counts["before"])
            or counts["entity"] != sum(counts[k] for k in kinds)
            or size("entity") != sum(size(k) for k in kinds)
            or consumed != size("entity") + sum(size(k) for k in spans)
            or size("amp") != 5 * counts["amp"] or size("angle") != 4 * counts["angle"]
            or size("quote") != 6 * counts["quote"]
            or size("decimal") < 4 * counts["decimal"] or size("hex") < 5 * counts["hex"]):
        raise ValueError(f"{key}: inconsistent XML entity spans")
    return (*key, counts["input"], consumed, counts["before"], size("before"), counts["between"],
            size("between"), size("after"), counts["literal"], size("literal"), counts["entity"], size("entity"),
            *(x for k in kinds for x in (counts[k], size(k))))


def utf8_runs(key, counts):
    """Reconcile the transition counts and the bytes in complete groups."""
    widths = ("two", "three", "four")
    groups = ("group2", "group3", "group4")
    transitions = ("first", "same", "change", "single", "gap")
    scalars = counts["scalar"]
    runs = scalars - counts["same"]
    grouped = sum(counts[g] * (16 // w) for w, g in enumerate(groups, 2))
    gaps = sum(counts[k + "_bytes"] for k in transitions)
    if (sum(counts[k] for k in widths) != scalars or sum(counts[k] for k in transitions) != scalars
            or sum(counts[k + "_bytes"] for k in widths) != counts["scalar_bytes"]
            or not bool(scalars) <= counts["first"] <= min(counts["input"], scalars)
            or counts["same_bytes"] or counts["change_bytes"] or counts["single_bytes"] != counts["single"]
            or counts["gap_bytes"] < 2 * counts["gap"]
            or gaps > sum(counts[k + "_bytes"] for k in ("ascii", "ascii64", "prefix", "tail"))
            or grouped - sum(counts[k] for k in groups) > counts["same"]
            or scalars - grouped > 7 * runs):
        raise ValueError(f"{key}: incomplete UTF-8 transitions")
    for w, (label, group) in enumerate(zip(widths, groups), 2):
        if (counts[label + "_bytes"] != w * counts[label] or counts[group] * (16 // w) > counts[label]
                or counts[group + "_bytes"] != counts[group] * (16 // w) * w):
            raise ValueError(f"{key}: inconsistent UTF-8 width or group size")
    return (*key, scalars, counts["scalar_bytes"], *(counts[k] for k in widths + transitions), gaps, runs,
            *(counts[k] for k in groups), grouped, sum(counts[g + "_bytes"] for g in groups))


JOIN_REASONS = ("initial", "numeric", "numeric_token", "short_head", "different", "short_tail", "short_token")
JOIN_SHAPES = ("plain", "token", "variable", "periodic")


def joined_urls(out, groups, transfers):
    """Reconcile the two physical copies of each flat row with the sizing decision."""
    expected, actual = Counter(), Counter()
    rows = []
    for key, counts in sorted(groups.items()):
        if key[-1] != "joined":
            continue
        n = counts["directory"]
        size = counts["directory_bytes"] + counts["tail_bytes"]
        if (not n or counts["tail"] != n or counts["directory_bytes"] < n
                or any(sum(counts[k] for k in keys) != n or sum(counts[k + "_bytes"] for k in keys) != size
                       for keys in (JOIN_REASONS, JOIN_SHAPES))
                or any(counts[k + "_bytes"] < counts[k] for k in JOIN_REASONS + JOIN_SHAPES)):
            raise ValueError(f"{key}: incomplete packed URL decisions")
        expected[key[:3], "calls"] += n * 2
        expected[key[:3], "bytes"] += size
        rows.append((*key[:-1], n, size, counts["directory_bytes"], counts["tail_bytes"],
                     *(v for k in JOIN_REASONS + JOIN_SHAPES for v in (counts[k], counts[k + "_bytes"]))))
    for key, counts in transfers.items():
        if key[4:6] == ("resolve_row_full", "measure_row_url"):
            actual[key[:3], "calls"] += counts["memcpy"]
            actual[key[:3], "bytes"] += counts["memcpy_bytes"]
    if expected != actual:
        raise ValueError(f"Packed URL copies differ from decisions: {expected - actual}, {actual - expected}")
    columns = " ".join(f"{k} {k}_bytes" for k in JOIN_REASONS + JOIN_SHAPES)
    save(out / "hls-url-sizing.csv", "fixture storage phase owner function caller rows bytes directory_bytes "
         "tail_bytes " + columns, rows)
    return dict(joined_urls=sum(r[6] for r in rows), joined_url_bytes=sum(r[7] for r in rows))


ATTRIBUTE_LENGTHS = {"one": (1, 1), "tiny": (2, 4), "short": (5, 15), "block": (16, 16),
                     "medium": (17, 63), "long": (64, 2**31 - 1)}


HLS_TRIM_HELPER = "mpd_hls_trim_line_utf8"
HLS_LEXER = "mpd_hls_next_attribute"


def reader_key(row, helpers, *, include_path=False):
    """Keep the logical reader and its caller when the compiler outlines a helper."""
    path = row["path"].split(" > ")
    while path and path[-1] in helpers:
        path.pop()
    if not path or not path[-1]:
        raise ValueError("Missing reader")
    key = row["fixture"], row["storage"], row["phase"], path[-2] if len(path) > 1 else "", path[-1]
    return (*key, " > ".join(path)) if include_path else key


def hls_line_key(row):
    return reader_key(row, ("mpd_hls_next_line_utf8", HLS_TRIM_HELPER, "mpd_find_either_byte"))


def hls_duration_key(row):
    helpers = ("profile_extinf", "read_extinf", "read_extinf_fraction", "mpd_find_either_byte")
    return reader_key(row, helpers, include_path=True)


def equality_key(row):
    return reader_key(row, ("profile_equality_mismatch", "mpd_bytes_equal_long"), include_path=True)


def live_row_key(row):
    helpers = ("profile_live_row", "append_segment", "append_part", "append_compact_row", "hls_compact_append")
    return reader_key(row, helpers, include_path=True)


def work_calls(out):
    """Index the physical calls used by all reconciliation checks in one pass."""
    counts = defaultdict(Counter)
    counts["sizing"] = {}
    counts["snapshot_children"] = defaultdict(Counter)
    counts["variable_sinks"] = defaultdict(Counter)
    if not (out / "calls.csv").exists():
        return counts
    for r in iter_rows(out / "calls.csv"):
        callee = r["callee"]
        if callee == "hls_read_snapshot_with_decimal" and r.get("owner") == HLS_RETENTION_READER:
            parent = r["path"].removesuffix(" > " + callee)
            counts["retention_tags"][r["fixture"], r["storage"], r["phase"], r["parent_id"], parent] += int(r["calls"])
        if callee in HLS_VARIABLE_SINKS and r.get("owner") == HLS_VARIABLE_READER:
            parent = r["path"].removesuffix(" > " + callee)
            key = r["fixture"], r["storage"], r["phase"], r["parent_id"], parent
            counts["variable_sinks"][key][callee] += int(r["calls"])
        if callee in ("read_part", "read_skip") and r.get("owner") == "read_snapshot":
            parent = r["path"].removesuffix(" > " + callee)
            key = r["fixture"], r["storage"], r["phase"], r["parent_id"], parent
            counts["snapshot_children"][key][callee.removeprefix("read_")] += int(r["calls"])
        if callee in COMPACT_OWNERS:
            counts["compact"][r["fixture"], r["storage"], r["phase"], callee] += int(r["calls"])
            if callee == "measure_run":
                key = r["fixture"], r["storage"], r["phase"], r["id"], r["path"]
                if key in counts["sizing"]:
                    raise ValueError(f"{key}: duplicate HLS sizing call")
                counts["sizing"][key] = r["owner"], r["function"], int(r["calls"])
            if callee == "hls_compact_append":
                counts[callee][live_row_key(r)] += int(r["calls"])
        elif callee == "hls_packed_token_read":
            counts[callee][r["fixture"], r["storage"], r["phase"], r["function"]] += int(r["calls"])
        elif callee == "hls_packed_store_variable":
            counts[callee][r["fixture"], r["storage"], r["phase"]] += int(r["calls"])
        elif callee in ("mpd_hls_read_media_event_line", HLS_TRIM_HELPER):
            counts[callee][hls_line_key(r)] += int(r["calls"])
        elif callee == "read_extinf_fraction":
            counts[callee][hls_duration_key(r)] += int(r["calls"])
        elif callee == "mpd_bytes_equal_long":
            counts[callee][equality_key(r)] += int(r["calls"])
        elif (callee in (HLS_RANGE_READER, HLS_DECIMAL_READER, URL_MARKER_READER, URL_SCHEME_READER, HLS_GEOMETRY_READER)
              or callee in XML_CONTROL_READERS or callee in (HLS_VARIABLE_READER, HLS_RETENTION_READER)
              or (callee == "read_snapshot" and r["owner"] in HLS_SNAPSHOT_ENTRIES)):
            key = r["fixture"], r["storage"], r["phase"], r["id"], r["path"]
            if key in counts[callee] or r["path"].split(" > ")[-2:] != [r["owner"], callee]:
                raise ValueError(f"{key}: invalid call to {callee}")
            counts[callee][key] = r["owner"], r["function"], int(r["calls"])
            if callee == HLS_GEOMETRY_READER and r["owner"] == "measure_run":
                counts["geometry_parent"][key] = (*key[:3], r["parent_id"], r["path"].removesuffix(" > " + callee))
        elif callee in (HLS_LEXER, "read_part"):
            counts[callee][reader_key(r, (HLS_LEXER,), include_path=True)] += int(r["calls"])
    return counts


ROW_MODES = ("ordinary", "affix", "recipe", "numeric_url", "token", "reference", "visit")
ROW_FLAGS = ("literal", "computed", "duration", "range", "inline", "callback", "valid", "invalid",
             "present", "gap", "whole", "explicit", "inferred", "bad_range", "commit", "accepted", "failed")


def hls_live_rows(out, groups, entries):
    """Reconcile the URL, storage and range decisions for each row reaching append_compact_row."""
    rows = []
    actual, totals = Counter(), Counter()
    for (key, kind), c in sorted(groups.items()):
        n = c["uri"]
        pending = c["pending_bytes"]
        if (not n or n != sum(c[m] for m in ROW_MODES)
                or c["uri_bytes"] != sum(c[m + "_bytes"] for m in ROW_MODES)
                or any(c[m + "_bytes"] < c[m] for m in ROW_MODES)
                or n != c["literal"] + c["computed"] or c["literal"] > c["affix"]
                or n != c["duration"] + c["range"] + c["inline"] + c["callback"]
                or c["callback"] != c["visit"]
                or n != c["valid"] + c["invalid"] or n != c["present"] + c["gap"]
                or n != c["whole"] + c["explicit"] + c["inferred"] + c["bad_range"]
                or c["numeric_url"] > c["inferred"] + c["bad_range"]
                or n != c["accepted"] + c["failed"]
                or not c["accepted"] <= c["commit"] + c["visit"] <= n
                or c["direct"] + c["pending"] != (n if kind == "segment" else 0)
                or pending < c["pending"] or any(c[op + "_bytes"] for op in (*ROW_FLAGS, "direct"))):
            raise ValueError(f"{key}: incomplete HLS {kind} row decisions")
        actual[key] += c["commit"]
        totals[kind] += n
        totals["pending"] += pending
        rows.append((*key[:5], kind, n, c["uri_bytes"], *(c[m] for m in ROW_MODES),
                     c["recipe_bytes"], c["numeric_url_bytes"],
                     *(c[op] for op in ROW_FLAGS), c["direct"], c["pending"], pending, key[-1]))
    if actual != entries:
        raise ValueError("Live rows disagree with calls to hls_compact_append")
    fields = " ".join((*ROW_MODES, "recipe_bytes", "numeric_url_bytes", *ROW_FLAGS))
    save(out / "hls-live-rows.csv", f"fixture storage phase caller owner kind rows uri_bytes {fields} "
         "direct pending pending_parts path", rows)
    return dict(hls_segment_rows=totals["segment"], hls_part_rows=totals["part"], hls_pending_parts=totals["pending"])


EQUALITY_EVENTS = ("small", "medium", "large", "block", "tail", "read", "overlap", "equal",
                   "block_diff", "tail_diff", "first", "middle", "last", "ahead", "unused")


def byte_equality(out, groups, entries):
    """Check the first mismatch, vector loads and overlapping tail reads per operand."""
    rows = []
    actual = Counter()
    for key, counts in sorted(groups.items()):
        def size(name):
            return counts[name + "_bytes"]

        calls = counts["small"] + counts["medium"] + counts["large"]
        actual[key] = calls
        total = size("small") + size("medium") + size("large")
        differences = counts["block_diff"] + counts["tail_diff"]
        prefix = size("block_diff") + size("tail_diff")
        loaded = size("block") + size("read")
        if (not calls or calls != counts["equal"] + differences
                or not 16 * counts["small"] <= size("small") <= 31 * counts["small"]
                or not 32 * counts["medium"] <= size("medium") <= 63 * counts["medium"]
                or size("large") < 64 * counts["large"]
                or counts["block"] < calls or size("block") != 16 * counts["block"]
                or counts["tail"] != calls - counts["block_diff"]
                or counts["read"] != counts["tail"] or counts["overlap"] != counts["tail"]
                or size("tail") > 15 * counts["tail"] or size("read") > 16 * counts["read"]
                or size("overlap") > 8 * counts["tail"] or size("read") != size("tail") + size("overlap")
                or counts["ahead"] != differences or counts["unused"] != differences
                or size("ahead") > 15 * differences
                or counts["first"] + counts["middle"] + counts["last"] != differences
                or counts["first"] > counts["block_diff"] or counts["middle"] > counts["block_diff"]
                or size("tail_diff") < 16 * counts["tail_diff"]
                or size("equal") < 16 * counts["equal"] or size("first") < 16 * counts["first"]
                or size("middle") < 33 * counts["middle"] or size("last") < 17 * counts["last"]
                or total != size("equal") + size("first") + size("middle") + size("last")
                or total != size("equal") + prefix + differences + size("ahead") + size("unused")
                or total != size("block") + size("tail") + size("unused")):
            raise ValueError(f"{key}: inconsistent long byte comparisons")
        rows.append((*key[:5], calls, total, counts["small"], counts["medium"], counts["large"],
                     counts["block"], size("block"), counts["tail"], size("tail"), loaded, size("overlap"),
                     counts["equal"], size("equal"), differences, prefix, counts["first"], counts["middle"],
                     counts["last"], counts["block_diff"], counts["tail_diff"], size("ahead"), size("unused"), key[-1]))
    if actual != entries:
        raise ValueError("Long comparisons disagree with calls to mpd_bytes_equal_long")
    save(out / "byte-equality.csv", "fixture storage phase caller owner calls input_bytes small medium large "
         "blocks vector_bytes tails tail_bytes loaded_bytes overlap_bytes equal equal_bytes different common_prefix_bytes "
         "first middle last block_diff tail_diff ahead_bytes unused_bytes path", rows)
    return dict(long_comparisons=sum(r[5] for r in rows), long_comparison_bytes=sum(r[6] for r in rows))


HLS_DECIMAL_READER = "read_decimal_with_fields"
HLS_DECIMAL_EVENTS = ("empty", "fields", "number", "trim", "exact", "wide", "retry", "whole", "point",
                      "fraction", "accepted", "missing", "overflow", "invalid")
HLS_DECIMAL_FIELDS = ("calls", "input_bytes", "empty", "fields", "trim_bytes", "exact", "exact_bytes", "wide",
                      "wide_bytes", "retry", "retry_bytes", "whole", "point", "fraction", "accepted", "missing",
                      "overflow", "invalid", "rejected")


def hls_decimals(out, groups, calls):
    """Check all bytes consumed by the general HLS decimal reader, including rejected suffixes."""
    if groups.keys() != calls.keys():
        raise ValueError("Incomplete HLS decimal calls")
    rows = []
    for key, c in sorted(groups.items()):
        owner, caller, n = calls[key]
        active = c["number"] + c["fields"]
        total = c["number_bytes"] + c["fields_bytes"]
        fallback = c["wide"] + c["retry"]
        fallback_bytes = c["wide_bytes"] + c["retry_bytes"]
        digits = c["whole"] + c["fraction"]
        rejected = c["missing"] + c["invalid"] + c["overflow"]
        if (n <= 0 or n != active + c["empty"] or active != c["trim"] or active != c["exact"] + fallback
                or c["empty_bytes"] or c["accepted_bytes"] or c["missing_bytes"]
                or c["fields_bytes"] < c["fields"] or c["number_bytes"] < c["number"]
                or total != c["trim_bytes"] + c["exact_bytes"] + fallback_bytes
                or not c["exact"] <= c["exact_bytes"] <= 16 * c["exact"]
                or c["wide_bytes"] < 17 * c["wide"] or c["retry_bytes"] > 16 * c["retry"]
                or fallback != c["accepted"] + rejected or c["missing"] > c["retry"] or c["point"] > fallback
                or c["invalid_bytes"] < c["invalid"] or c["overflow"] > c["wide"]
                or any(c[k] != c[k + "_bytes"] for k in ("whole", "fraction", "point"))
                or digits < c["accepted"] + c["overflow"] or (c["fraction"] and not c["point"])
                or fallback_bytes != digits + c["point"] + c["invalid_bytes"] + c["overflow_bytes"]):
            raise ValueError(f"{key}: inconsistent HLS decimal work")
        counts = dict(calls=n, input_bytes=total, rejected=rejected + c["empty"])
        rows.append((*key[:4], owner, caller, *(counts.get(f, c[f]) for f in HLS_DECIMAL_FIELDS), key[-1]))
    save(out / "hls-decimals.csv", "fixture storage phase call_id owner caller " + " ".join(HLS_DECIMAL_FIELDS) +
         " path", rows)
    return dict(hls_decimal_reads=sum(n for _, _, n in calls.values()),
                hls_decimal_fallbacks=sum(c["wide"] + c["retry"] for c in groups.values()))


def hls_decimal_costs(out, prepared):
    stages = {"mpd_trim_utf8": "trim", "hls_read_decimal_fields": "fields",
              "hls_read_decimal_fields_short_fraction": "fields", "hls_read_short_fraction": "fields"}
    return hls_number_costs(out, prepared, "decimal", HLS_DECIMAL_READER, HLS_DECIMAL_FIELDS, stages)

HLS_RANGE_READER = "mpd_parse_hls_byte_range_utf8"
HLS_RANGE_EVENTS = ("empty", "short", "long", "prefix", "whole", "at", "search", "bare", "split", "retry",
                    "size", "narrow", "wide", "implicit", "explicit", "invalid")
HLS_RANGE_FIELDS = ("calls", "input_bytes", "empty", "short", "long", "prefix_bytes", "whole", "at", "search",
                    "search_bytes", "split", "retry", "fast", "size_digits", "offset_digits", "wide",
                    "implicit", "explicit", "invalid")


def hls_ranges(out, groups, calls):
    """Match byte-range syntax, both offset paths and outcomes to the exact calling edge."""
    if groups.keys() != calls.keys():
        raise ValueError("Incomplete HLS byte range calls")
    rows = []
    for key, c in sorted(groups.items()):
        owner, caller, n = calls[key]
        active = c["short"] + c["long"]
        total = c["short_bytes"] + c["long_bytes"]
        fast = c["wide"] + c["narrow"]
        offsets = c["wide_bytes"] + c["narrow_bytes"]
        quick_bytes = c["size_bytes"] + fast + offsets
        if (not n or n != active + c["empty"] or c["empty_bytes"] or active != c["prefix"]
                or not c["short"] <= c["short_bytes"] <= 18 * c["short"] or c["long_bytes"] < 19 * c["long"]
                or active != c["whole"] + c["at"] + c["search"] or c["search"] != c["bare"] + c["split"]
                or total != c["prefix_bytes"] + c["at"] + c["at_bytes"] + c["search_bytes"]
                or not c["whole"] <= c["whole_bytes"] <= min(18 * c["whole"], c["prefix_bytes"])
                or c["prefix_bytes"] > c["short_bytes"]
                or not c["search"] <= c["search_bytes"] <= c["bare_bytes"] + c["split_bytes"]
                or c["whole_bytes"] + c["bare_bytes"] + c["split_bytes"] + c["at"] + c["at_bytes"] > total
                or fast != c["size"] or fast + c["retry"] > c["at"] or fast + c["whole"] > c["short"]
                or not fast <= c["size_bytes"] <= c["prefix_bytes"] - c["whole_bytes"]
                or quick_bytes > 18 * fast or not c["narrow"] <= c["narrow_bytes"] <= 7 * c["narrow"]
                or not 8 * c["wide"] <= c["wide_bytes"] <= 16 * c["wide"]
                or not c["retry"] <= c["retry_bytes"] <= c["at_bytes"] - offsets
                or c["implicit"] > c["whole"] + c["bare"] or c["explicit"] > c["retry"] + c["split"]
                or not c["implicit"] <= c["implicit_bytes"] <= c["whole_bytes"] + c["bare_bytes"]
                or c["explicit_bytes"] < 3 * c["explicit"] or c["invalid_bytes"] < c["invalid"]
                or active != fast + c["implicit"] + c["explicit"] + c["invalid"]
                or total != quick_bytes + c["implicit_bytes"] + c["explicit_bytes"] + c["invalid_bytes"]):
            raise ValueError(f"{key}: inconsistent HLS byte range work")
        counts = dict(calls=n, input_bytes=total, fast=fast, size_digits=c["size_bytes"], offset_digits=offsets,
                      explicit=c["explicit"] + fast, invalid=c["invalid"] + c["empty"])
        rows.append((*key[:4], owner, caller, *(counts.get(f, c[f]) for f in HLS_RANGE_FIELDS), key[-1]))
    save(out / "hls-ranges.csv", "fixture storage phase call_id owner caller " + " ".join(HLS_RANGE_FIELDS) +
         " path", rows)
    return dict(hls_range_reads=sum(n for _, _, n in calls.values()), hls_fast_ranges=sum(c["size"] for c in groups.values()))


def hls_number_costs(out, prepared, name, reader, fields, stages):
    """Pool tags in the same parser phase when their numeric reader is shared."""
    groups = defaultdict(Counter)
    for r in iter_rows(out / f"hls-{name}s.csv"):
        key = r["fixture"], r["storage"], r["phase"]
        groups[key].update({k: int(r[k]) for k in fields})
    return single_reader_costs(out, prepared, f"hls-{name}-costs.csv", reader, groups, fields, stages)


def hls_range_costs(out, prepared):
    stages = {"mpd_read_short_decimal_prefix": "digits", "mpd_find_either_byte": "search",
              "read_general_integer": "checked", "mpd_add_offset": "checked"}
    return hls_number_costs(out, prepared, "range", HLS_RANGE_READER, HLS_RANGE_FIELDS, stages)


HLS_RETENTION_READER = "retain_source_events"
HLS_RETENTION_KINDS = ("bypass", "part", "ignored", "declaration", "type", "uri", "pass")
HLS_RETENTION_OUTCOMES = ("copied", "reused", "failed")
HLS_RETENTION_EVENTS = ("measure", "read", "direct", "inspect", "visit", "longest", "unvisited", "window",
                        "retained", *HLS_RETENTION_KINDS, *HLS_RETENTION_OUTCOMES)
HLS_RETENTION_FIELDS = ("calls", "measure", "read", "direct", "inspect", "offered", "visited", "unvisited",
                        "input_bytes", *HLS_RETENTION_KINDS, *(k + "_bytes" for k in HLS_RETENTION_KINDS),
                        "longest", "window", "retained",
                        "copied", "copied_bytes", "reused", "reused_bytes", "failed", "failed_bytes")


def hls_retention(out, groups, calls, children):
    """Check the batch prefix that can be processed before a seekable source refills its window."""
    if groups.keys() != calls.keys() or not children.keys() <= calls.keys():
        raise ValueError("Missing HLS retention calls")
    rows = []
    for key, c in sorted(groups.items()):
        owner, caller, n = calls[key]
        offered = c["measure_bytes"] + c["read_bytes"]
        complete = c["window_bytes"] + c["retained_bytes"]
        written = c["copied"] + c["reused"]
        if (n <= 0 or caller != c["caller"] or n != c["measure"] + c["read"] or n != c["direct"] + c["inspect"]
                or (c["measure"] and caller != "measure_seekable_storage")
                or (c["read"] and caller != "read_seekable_media_events")
                or offered != c["direct_bytes"] + c["inspect_bytes"] or offered != c["visit"] + c["unvisited_bytes"]
                or n != c["window"] + c["retained"] + c["failed"] or c["failed"] != c["unvisited"]
                or complete + c["failed"] > c["visit"] or (not c["failed"] and complete != c["visit"])
                or not c["retained"] <= written <= c["visit"] - c["window_bytes"] - c["failed"]):
            raise ValueError(f"{key}: inconsistent HLS retention batches")
        if (c["visit"] != sum(c[k] for k in HLS_RETENTION_KINDS)
                or c["visit_bytes"] != sum(c[k + "_bytes"] for k in HLS_RETENTION_KINDS)
                or c["bypass"] > c["direct_bytes"]
                or c["part"] + c["ignored"] + c["declaration"] > c["inspect_bytes"]
                or c["part_bytes"] < 12 * c["part"] or c["longest"] > min(c["uri"], c["measure_bytes"])
                or c["longest_bytes"] > c["uri_bytes"] or c["ignored"] + c["declaration"] != children[key]
                or c["type"] + c["declaration"] != written + c["failed"]
                or c["type_bytes"] + c["declaration_bytes"] != sum(c[k + "_bytes"] for k in HLS_RETENTION_OUTCOMES)):
            raise ValueError(f"{key}: inconsistent HLS retention events")
        counts = dict(calls=n, offered=offered, visited=c["visit"], input_bytes=c["visit_bytes"],
                      unvisited=c["unvisited_bytes"])
        rows.append((*key[:4], owner, caller, *(counts.get(f, c[f]) for f in HLS_RETENTION_FIELDS), key[-1]))
    save(out / "hls-retention.csv", "fixture storage phase call_id owner caller " + " ".join(HLS_RETENTION_FIELDS) +
         " path", rows)
    return dict(hls_retention_batches=sum(n for _, _, n in calls.values()),
                hls_retention_events=sum(c["visit"] for c in groups.values()))


def hls_retention_costs(out, prepared):
    return caller_costs(out, prepared, "hls-retention", HLS_RETENTION_READER, HLS_RETENTION_FIELDS,
                        "hls-retention.csv", physical=True)


def hls_source_costs(out):
    """Match the driver's marker scan and file callbacks to the requests that incurred them."""
    marker = "hls-variable-scan"
    sites = {}
    for r in iter_rows(out / "history-sites.csv"):
        if r["record"] in sites or r["phase"] not in HISTORY_PHASES or r["api"] not in HISTORY_APIS:
            raise ValueError("Invalid history sample site")
        sites[r["record"]] = r

    amounts, records = defaultdict(Counter), defaultdict(list)
    for r in iter_rows(out / "owners.csv"):
        phase = r["phase"]
        if phase != marker and phase not in HISTORY_PHASES:
            continue
        if r["boundary"] != "snapshot":
            raise ValueError("Unexpected prepared HLS source work")
        source = "uses_hls_variables"
        if phase != marker:
            site = sites.pop(r["record"], None)
            if (not site or site["sample_owner"] != r["owner"] or any(site[k] != r[k] for k in
                    ("fixture", "storage", "phase", "operation", "samples", "estimated_ns"))):
                raise ValueError("HLS history sample differs from recorded callback")
            source = site["api"]
        key = r["fixture"], r["storage"], source, phase
        n = int(r["samples"])
        file = r["evidence"] == "driver_call" and r["operation"] in ("fread", "fseek")
        ns = float(r["estimated_ns"])
        amounts[key].update(samples=n, ns=ns, file=n if file else 0, file_ns=ns if file else 0)
        records[key].append(r["record"])
    if sites:
        raise ValueError("Missing HLS history sample")

    rows, totals, seen = [], Counter(), set()
    for name in ("hls-variable-scans.csv", "history-callbacks.csv"):
        for r in iter_rows(out / name):
            scan = name == "hls-variable-scans.csv"
            source, phase = ("uses_hls_variables", marker) if scan else (r["api"], r["phase"])
            key = r["fixture"], r["storage"], source, phase
            a = amounts.pop(key, Counter())
            requests = int(r["searches"] if scan else r["requests"])
            size = int(r["consumed_bytes"] if scan else r["read_bytes"])
            if (key in seen or requests <= 0 or size < 0 or (scan and int(r["loaded_bytes"]) < size)
                    or (not scan and (source not in HISTORY_APIS or phase not in HISTORY_PHASES))
                    or int(r["samples"]) != a["samples"] or not isclose(float(r["estimated_ns"]), a["ns"], abs_tol=0.00005)):
                raise ValueError(f"{key}: inconsistent HLS source cost")
            seen.add(key)
            status = cost_status(totals, a["samples"], source, requests)
            rows.append((*key[:2], "snapshot", phase, source, status, requests, size, r["loaded_bytes"] if scan else "",
                         a["file"], a["file_ns"] if a["file"] else "", a["samples"],
                         a["ns"] if a["samples"] else "", " ".join(records[key])))
    if amounts:
        raise ValueError("Uncounted HLS source samples")
    save(out / "hls-source-costs.csv", "fixture storage boundary phase source status requests source_bytes "
         "loaded_bytes file_samples file_ns samples estimated_ns records", rows)
    return dict(totals)


def transfer_costs(out, prepared):
    """A transfer must have the same operation, machine owner and innermost source location in both builds."""
    fields = ("calls", "bytes", *TRANSFER_SIZES)
    counters, amounts, records = defaultdict(Counter), defaultdict(Counter), defaultdict(list)
    for r in iter_rows(out / "transfers.csv"):
        prefix = r["fixture"], r["storage"]
        phase = r["phase"]
        boundaries = ("snapshot", "prepared") if phase == prepared[prefix] else ("snapshot",)
        for boundary in boundaries:
            key = (*prefix, boundary, phase, r["owner"], r["function"], r["site"], r["operation"])
            counters[key].update({k: int(r[k]) for k in fields})
    for r in iter_rows(out / "owners.csv"):
        if r["evidence"] != "transfer_call":
            continue
        key = (*(r[k] for k in COST_FIELDS), r["owner"], r["context_function"], r["context_site"], r["operation"])
        n = int(r["samples"])
        ns = float(r["estimated_ns"])
        amounts[key].update(samples=n, estimated_ns=ns)
        records[key].append(r["record"])
    return write_reader_costs(out, "transfer-costs.csv", counters, fields, (), amounts, records,
                              identity=("owner", "function", "site", "operation"))


def transfer_source(row):
    """Use a line in the leaf or its immediate inlined caller. Keep the missing leaf's name in the key."""
    function, site = row["context_function"], row["context_site"]
    chain = row["path"].split(" > ")
    if not site or not function or chain[0] != row["owner"] or chain.count(function) != 1:
        return None
    if chain[-1] == function:
        return function, site, "", row["operation"]
    if len(chain) >= 2 and chain[-2] == function and chain[-1]:
        return function, site, chain[-1], row["operation"]
    return None


def transfer_source_costs(out, prepared, counter, counted):
    """Pool copies at the same source site within one translation unit, across inlining decisions."""
    unit = function_lookup(counted)
    groups, pcs, machines = defaultdict(Counter), defaultdict(set), defaultdict(set)
    for r in iter_rows(out / "transfers.csv"):
        if r["module"] != str(counter):
            continue
        obj = unit(int(r["pc"], 16), r["owner"])
        function, site, callee = r["function"], r["site"], ""
        if not site:
            # trace() may use a physical parent when there is no inline frame.
            if function == r["owner"] or not r["call_site"] or not r["caller"] or not function:
                continue
            function, site, callee = r["caller"], r["call_site"], function
        if not function:
            continue
        prefix = r["fixture"], r["storage"]
        boundaries = ("snapshot", "prepared") if r["phase"] == prepared[prefix] else ("snapshot",)
        for boundary in boundaries:
            key = (*prefix, boundary, r["phase"], obj, function, site, callee, r["operation"])
            groups[key].update(calls=int(r["calls"]), bytes=int(r["bytes"]))
            machines[key].add(r["owner"])
            pcs[key].add(r["pc"])

    owners = {r["record"]: r for r in iter_rows(out / "owners.csv") if r["evidence"] == "transfer_call"}
    links = owner_links(out, owners)
    records, samples = defaultdict(list), defaultdict(set)
    for i, r in owners.items():
        source, obj = transfer_source(r), links[i]["object"]
        if not source or not obj:
            continue
        key = (*(r[k] for k in COST_FIELDS), obj, *source)
        records[key].append(i)
        samples[key].add(r["owner"])

    totals, rows = Counter(), []
    for key in sorted(groups.keys() | records.keys()):
        counts, ids = groups[key], records[key]
        n = sum(int(owners[i]["samples"]) for i in ids)
        ns = fsum(float(owners[i]["estimated_ns"]) for i in ids)
        status = cost_status(totals, n, key[-1], counts["calls"])
        rows.append((*key, status, counts["calls"] or "", counts["bytes"] if counts["calls"] else "",
                     " ".join(sorted(machines[key])), " ".join(sorted(pcs[key])),
                     " ".join(sorted(samples[key])), n, ns if n else "", " ".join(ids)))
    save(out / "transfer-source-costs.csv", "fixture storage boundary phase object function site inline_callee "
         "operation status calls bytes counter_owners counter_pcs sample_owners samples estimated_ns records", rows)
    return dict(totals)


def equality_costs(out, prepared):
    """A tail comparison inside a long read still belongs to the physical caller of the long helper."""
    reader = "mpd_bytes_equal_long"
    fields = ("calls", "input_bytes", "loaded_bytes", "overlap_bytes", "unused_bytes", "equal", "different",
              "common_prefix_bytes")
    counters = cost_groups(out, prepared, "byte-equality.csv", "owner", fields)
    sites = caller_sites(out, reader)
    amounts, records = defaultdict(Counter), defaultdict(list)
    for r in iter_rows(out / "owners.csv"):
        path = r["path"].split(" > ")
        if r["evidence"] != "instruction" or reader not in path:
            continue
        owner = verified_caller(sites, r, reader, physical=True) if path[0] == reader else path[0]
        key = (*(r[k] for k in COST_FIELDS), owner)
        stage = "tail" if "mpd_bytes_equal_short" in path[path.index(reader) + 1:] else "body"
        n, ns = int(r["samples"]), float(r["estimated_ns"])
        amounts[key].update({stage: n, stage + "_ns": ns, "samples": n, "estimated_ns": ns})
        records[key].append(r["record"])
    if sites:
        raise ValueError("Unmatched long comparison caller records")
    return write_reader_costs(out, "equality-costs.csv", counters, fields, ("body", "tail"), amounts, records,
                              identity=("owner",))


def equality_unit_costs(out, prepared, paths):
    """Charge the comparison helper's own work to its object, independently of caller verification."""
    reader = "mpd_bytes_equal_long"
    fields = ("input_bytes", "loaded_bytes", "equal", "different", "first", "middle", "last")
    units, ids, calls = defaultdict(Counter), defaultdict(list), defaultdict(Counter)
    for (name, mode, phase, obj, callee), hits in paths.items():
        if callee != reader:
            continue
        key = name, mode, phase, obj
        for (_, chain), edge in hits:
            if chain[-1] != (obj, reader) or edge["callee"] != reader or edge["id"] in ids[key]:
                raise ValueError(f"{key}: inconsistent comparison edge")
            n = int(edge["calls"])
            ids[key].append(edge["id"])
            calls[key]["calls"] += n
            units[equality_key(edge)][obj] += n

    for r in iter_rows(out / "byte-equality.csv"):
        key = tuple(r[k] for k in ("fixture", "storage", "phase", "caller", "owner", "path"))
        split = units.pop(key, Counter())
        if not split or split.total() != int(r["calls"]):
            raise ValueError(f"{key}: comparison totals differ from the counted paths")
        for obj, n in split.items():
            group = calls[*key[:3], obj]
            if len(split) == 1:
                group.update({k: int(r[k]) for k in fields})
            else:
                group["shared_path_calls"] += n
    if units:
        raise ValueError("Missing comparison paths")

    counters = defaultdict(Counter)
    for key, c in calls.items():
        name, mode, phase, obj = key
        if c["calls"] != c["equal"] + c["different"] + c["shared_path_calls"]:
            raise ValueError(f"{key}: inconsistent comparison outcomes by object")
        c["call_ids"] = " ".join(ids[key])
        counters[name, mode, "snapshot", phase, obj] = c
        if prepared[name, mode] == phase:
            counters[name, mode, "prepared", phase, obj] = c

    owners = {r["record"]: r for r in iter_rows(out / "owners.csv")
              if r["evidence"] == "instruction" and r["owner"] == reader}
    links = owner_links(out, owners)
    sites = caller_sites(out, reader)
    jumps = {}
    for r in iter_rows(out / "parser-jumps.csv"):
        if r["sampled"] == reader:
            i = r["record"]
            if i in jumps or sites.get(i, {}).get("status") != "unverified":
                raise ValueError(f"{i}: comparison jump without a unique unverified call")
            jumps[i] = r
    amounts, records = defaultdict(Counter), defaultdict(list)
    for i, r in owners.items():
        obj = links[i]["object"]
        key = (*(r[k] for k in COST_FIELDS), obj)
        direct = verified_caller(sites, r, reader, physical=True)
        stage = "direct" if direct else "unverified"
        jump = jumps.pop(i, None)
        if jump:
            if jump["sampled_object"] != obj or jump["samples"] != r["samples"]:
                raise ValueError(f"{i}: inconsistent comparison jump")
            if jump["status"] == "single" and jump["matching_paths"] == "1" and len(jump["stack_matches"].split()) == 1:
                evidence = jump["evidence_ids"].split()
                if key not in counters or not evidence or not set(evidence).issubset(counters[key]["call_ids"].split()):
                    raise ValueError(f"{i}: comparison jump outside its object")
                stage = "jump"
        n, ns = int(r["samples"]), float(r["estimated_ns"])
        amounts[key].update({stage: n, stage + "_ns": ns, "samples": n, "estimated_ns": ns})
        records[key].append(i)
    if sites or jumps:
        raise ValueError("Unmatched comparison site")
    return write_reader_costs(out, "equality-unit-costs.csv", counters, ("calls", "shared_path_calls", *fields, "call_ids"),
                              ("direct", "jump", "unverified"), amounts, records, identity=("object",))


def hls_attributes(out, attributes, fields, entries):
    """Reconcile the attribute cursor with each outlined call and each PART field list."""
    outlined, parts = Counter(), Counter()
    rows = []
    for key, c in sorted(attributes.items()):
        calls, accepted = c["input"], c["accepted"]
        consumed = c["accepted_bytes"] + c["miss_bytes"]
        if (not calls or calls != accepted + c["miss"] + c["empty"] or c["empty_bytes"]
                or not accepted == c["rest"] == c["name"] == c["value"]
                or c["miss_bytes"] < c["miss"] or min(c["name_bytes"], c["value_bytes"]) < accepted
                or c["name_bytes"] + c["value_bytes"] + accepted > c["accepted_bytes"]
                or c["input_bytes"] != consumed + c["rest_bytes"]):
            raise ValueError(f"{key}: incomplete HLS attribute scan")
        outlined[key] = c["outlined"]
        rows.append((*key[:5], calls, c["outlined"], accepted, c["empty"], c["miss"], consumed,
                     c["name_bytes"], c["value_bytes"], key[-1]))
    if outlined != entries[HLS_LEXER]:
        raise ValueError("HLS attribute scans disagree with outlined calls")
    save(out / "hls-attributes.csv", "fixture storage phase caller owner calls outlined accepted empty miss "
         "consumed_bytes name_bytes value_bytes path", rows)

    rows = []
    for key, c in sorted(fields.items()):
        parts[key] = calls = c["input"]
        a = attributes.get(key, Counter())
        if (not calls or calls != c["full"] + c["partial"] + c["fallback"] or c["rest"] != calls
                or c["fallback_bytes"] or c["full_bytes"] < 18 * c["full"]
                or c["partial_bytes"] < 19 * c["partial"] or c["rest_bytes"] < c["partial"]
                or c["input_bytes"] != c["full_bytes"] + c["partial_bytes"] + c["rest_bytes"]
                or c["rest_bytes"] != a["accepted_bytes"] + a["miss_bytes"]
                or a["input"] != a["accepted"] + calls):
            raise ValueError(f"{key}: incomplete HLS part fields")
        rows.append((*key[:5], calls, c["input_bytes"], c["full"], c["partial"], c["fallback"], c["rest_bytes"],
                     a["input"], a["accepted"], a["empty"], a["miss"], key[-1]))
    if parts != entries["read_part"]:
        raise ValueError("HLS field lists disagree with calls to read_part")
    save(out / "hls-part-fields.csv", "fixture storage phase caller owner calls input_bytes full partial fallback "
         "rest_bytes lexer_calls accepted empty miss path", rows)
    return dict(hls_attribute_reads=sum(c["input"] for c in attributes.values()), hls_part_fields=sum(parts.values()))


HLS_WIDTHS = tuple(f"width{i}" for i in range(1, 8))
HLS_DURATION_PATHS = ("digit", "framed", "fraction", "general", "invalid")


def hls_durations(out, groups, entries):
    """Reconcile each EXTINF field with its parser calls, commas and fractional digits."""
    rows = []
    actual = Counter()
    for key, counts in sorted(groups.items()):
        def size(name):
            return counts[name + "_bytes"]

        calls = counts["fields"] + counts["number"]
        actual[key] = calls - counts["digit"]
        total = size("fields") + size("number")
        number = sum(size(name) for name in HLS_DURATION_PATHS)
        digits = sum(size(k) for k in HLS_WIDTHS)
        short = counts["framed"] + counts["fraction"]
        hits = counts["find_first"]
        searches = hits + counts["find_miss"] + counts["find_final_miss"]
        consumed = sum(size(k) for k in ("find_first", "find_miss", "find_final_miss"))
        if (not calls or calls != sum(counts[name] for name in HLS_DURATION_PATHS)
                or total != number + counts["title"] + size("title")
                or counts["digit"] != size("digit")
                or counts["find_second"] or counts["find_search"] != searches
                or searches != calls - counts["digit"] - counts["framed"]
                or not 0 <= counts["title"] - hits - counts["framed"] <= counts["digit"]
                or consumed != number - size("digit") - size("framed") + hits
                or not consumed <= size("find_search") <= consumed + size("title")
                or any(size(k) != i * counts[k] for i, k in enumerate(HLS_WIDTHS, 1))
                or sum(counts[k] for k in HLS_WIDTHS) != short
                or digits + 2 * short != size("framed") + size("fraction")):
            raise ValueError(f"{key}: inconsistent HLS duration accounting")
        rows.append((*key[:5], calls, total, counts["fields"], *(counts[k] for k in HLS_DURATION_PATHS),
                     number, counts["title"], size("title"), searches, size("find_search"),
                     *(counts[k] for k in HLS_WIDTHS), key[-1]))
    if actual != entries:
        raise ValueError("HLS duration paths disagree with calls to read_extinf_fraction")
    save(out / "hls-durations.csv", "fixture storage phase caller owner calls input_bytes fields digit framed "
         "fraction general invalid number_bytes commas title_bytes searches search_bytes " + " ".join(HLS_WIDTHS) + " path",
         rows)
    return dict(hls_durations=sum(r[5] for r in rows), hls_fraction_reads=sum(actual.values()))


COST_FIELDS = ["fixture", "storage", "boundary", "phase"]
COST_VIEWS = ("delimiter", "hls-event", "hls-media", "hls-part", "hls-run", "hls-append", "hls-url", "hls-token",
              "hls-range", "hls-decimal", "hls-source", "equality", "transfer", "url-cache", "url-resolver", "utf8",
              "url-marker", "url-scheme", "hls-geometry", "hls-snapshot", "hls-retention", "transfer-source",
              "equality-unit", "hls-variable", "hls-expansion", "xml-control", "xml-resolution", "xml-scan", "xml-value")


def cost_evidence(name, row, r):
    if name == "equality-unit":
        return r["evidence"] == "instruction" and r["owner"] == "mpd_bytes_equal_long"
    if name == "transfer-source":
        return (r["evidence"] == "transfer_call" and r["owner"] in row["sample_owners"].split()
                and transfer_source(r) == (row["function"], row["site"], row["inline_callee"], row["operation"]))
    if name == "hls-source":
        return r["boundary"] == "snapshot" and r["phase"] in ("hls-variable-scan", *HISTORY_PHASES)
    if name == "transfer":
        return (r["evidence"] == "transfer_call" and row["owner"] == r["owner"] and row["operation"] == r["operation"]
                and row["function"] == r["context_function"] and row["site"] == r["context_site"]
                and (row["status"] != "matched" or (row["owner"] and row["function"] and row["site"])))
    return r["evidence"] == "instruction"


def cost_coverage(out):
    """Partition owner records by their support in the detailed cost views."""
    owners, views = {}, defaultdict(dict)
    for i, row in enumerate(iter_rows(out / "owners.csv"), 1):
        if row["record"] != str(i) or int(row["samples"]) <= 0:
            raise ValueError(f"{i}: invalid cost owner record")
        owners[str(i)] = row

    states = ("matched", "no_caller", "no_counter")
    object_links = None
    for name in COST_VIEWS:
        for row in iter_rows(out / (name + "-costs.csv")):
            records = row["records"].split()
            status = row["status"]
            if status == "unsampled":
                if records or int(row["samples"]) or row["estimated_ns"]:
                    raise ValueError(f"{name}: unexpected samples")
                continue
            if not records or status not in states:
                raise ValueError(f"{name}: missing cost evidence")
            if name in ("transfer-source", "equality-unit"):
                if object_links is None:
                    object_links = owner_links(out, owners)
                if not row["object"] or any(object_links.get(i, {}).get("object") != row["object"] for i in records):
                    raise ValueError(f"{name}: inconsistent object")
            for record in records:
                r = owners.get(record)
                if (r is None or not cost_evidence(name, row, r) or name in views[record]
                        or any(row[k] != r[k] for k in COST_FIELDS)):
                    raise ValueError(f"{name}: inconsistent cost record {record}")
                views[record][name] = status
            if (sum(int(owners[i]["samples"]) for i in records) != int(row["samples"])
                    or not isclose(fsum(float(owners[i]["estimated_ns"]) for i in records),
                                   float(row["estimated_ns"]), rel_tol=1e-12)):
                raise ValueError(f"{name}: inconsistent cost totals")

    fields = (*COST_FIELDS, "evidence", "owner_module", "owner", "operation")
    groups, totals = defaultdict(list), Counter()
    for record, r in owners.items():
        links = views[record]
        matches = sum(v == "matched" for v in links.values())
        status = ("shared" if matches > 1 else "single" if matches else "unmatched" if links else "outside")
        labels = (" ".join(k for k, v in links.items() if v == state) for state in states)
        groups[*(r[k] for k in fields), status, *labels].append(record)
        totals[status] += int(r["samples"])
    rows = [(*key, sum(int(owners[i]["samples"]) for i in ids),
             fsum(float(owners[i]["estimated_ns"]) for i in ids), " ".join(ids))
            for key, ids in sorted(groups.items())]
    save(out / "cost-coverage.csv", " ".join((*fields, "status", *states, "samples", "estimated_ns", "records")), rows)
    return dict(totals)


def owner_links(out, owners):
    """Retain the sampled object when local symbols share a name in the Release library."""
    links = {}
    for boundary, prefix in (("snapshot", ""), ("prepared", "prepared-")):
        for r in iter_rows(out / (prefix + "owner-paths.csv")):
            for i in r["records"].split():
                if i not in owners:
                    continue
                if (i in links or owners[i]["boundary"] != boundary
                        or any(r[k] != owners[i][k] for k in ("fixture", "storage", "phase", "owner"))):
                    raise ValueError(f"{i}: inconsistent owner path")
                links[i] = r
    if links.keys() != owners.keys():
        raise ValueError("Missing owner paths")
    return links


def owner_units(out):
    """Split owner totals by translation unit and preserve unrounded sample weights."""
    fields = "storage boundary workload phase evidence owner_module owner operation".split()
    states = ("single", "shared", "outside", "unmatched")
    owners = {r["record"]: r for r in iter_rows(out / "owners.csv")}
    links = owner_links(out, owners)
    coverage = {}
    for r in iter_rows(out / "cost-coverage.csv"):
        for i in r["records"].split():
            if (i not in owners or i in coverage or r["status"] not in states
                    or any(r[k] != owners[i][k] for k in (*COST_FIELDS, "owner"))):
                raise ValueError(f"{i}: inconsistent owner coverage")
            coverage[i] = r["status"]
    if coverage.keys() != owners.keys():
        raise ValueError("Missing owner coverage")

    def clock(r):
        return r["fixture"], r["storage"], r["boundary"], r["workload"]

    timing, remaining = {}, {}
    for t in iter_rows(out / "timing.csv"):
        key = clock(t)
        if key in timing or int(t["samples"]) <= 0:
            raise ValueError(f"{key}: invalid owner timing")
        timing[key] = float(t["median_ns"]), int(t["samples"])
        remaining[key] = int(t["samples"])
    totals, groups, weights = defaultdict(Counter), defaultdict(lambda: defaultdict(list)), {}
    for i, r in owners.items():
        key = clock(r)
        n = int(r["samples"])
        if key not in timing or not 0 < n <= remaining[key]:
            raise ValueError(f"{i}: invalid owner sample count")
        elapsed, samples = timing[key]
        remaining[key] -= n
        weights[i] = elapsed * n / samples
        if round(weights[i], 4) != float(r["estimated_ns"]):
            raise ValueError(f"{i}: incorrect owner sample weight")
        label = tuple(r[k] for k in fields)
        totals[label].update(samples=n, ns=weights[i])
        groups[label][links[i]["object"]].append(i)
    for r in iter_rows(out / "owner-totals.csv"):
        label = tuple(r[k] for k in fields)
        total = totals.pop(label, None)
        if (not total or total["samples"] != int(r["samples"])
                or round(total["ns"], 4) != float(r["estimated_ns"])):
            raise ValueError(f"{label}: inconsistent owner total")
    if totals or any(remaining.values()):
        raise ValueError("Incomplete owner totals")

    rows = []
    split_groups = split_samples = 0
    for label, objects in groups.items():
        units = len(objects.keys() - {""})
        split_groups += units > 1
        for unit, ids in objects.items():
            counts = Counter()
            for i in ids:
                counts[coverage[i]] += int(owners[i]["samples"])
            if units > 1:
                split_samples += counts.total()
            ns = fsum(weights[i] for i in ids)
            gaps = fsum(weights[i] for i in ids if coverage[i] in ("outside", "unmatched"))
            rows.append((*label, unit, units, len({owners[i]["fixture"] for i in ids}), counts.total(),
                         *(counts[state] for state in states), round(ns, 4), round(gaps, 4), " ".join(ids)))
    save(out / "owner-units.csv", " ".join((*fields, "object", "units", "fixtures", "samples", *states,
         "estimated_ns", "gap_ns", "records")), sorted(rows, key=lambda row: -row[-3]))
    return dict(groups=len(rows), split_groups=split_groups, split_samples=split_samples)

def transfer_hints(out):
    """Look for changes in inlining without relaxing the transfer cost join."""
    hints = defaultdict(set)
    for r in iter_rows(out / "transfers.csv"):
        key = r["fixture"], r["storage"], r["phase"], r["operation"]
        if r["site"]:
            hints[*key, r["function"], r["site"]].add(("other_owner", r["owner"], r["pc"]))
        elif r["call_site"]:
            hints[*key, r["caller"], r["call_site"]].add(("enclosing_site", r["owner"], r["pc"]))
    return hints


def cost_gaps(out):
    """Rank the remaining gaps and retain the strength of the evidence for each possible path."""
    gaps, totals = {}, Counter()
    for r in iter_rows(out / "cost-coverage.csv"):
        if r["status"] in ("outside", "unmatched"):
            totals[r["status"]] += int(r["samples"])
            for i in r["records"].split():
                if i in gaps:
                    raise ValueError(f"{i}: duplicate cost gap")
                gaps[i] = r

    owners = {r["record"]: r for r in iter_rows(out / "owners.csv") if r["record"] in gaps}
    if owners.keys() != gaps.keys():
        raise ValueError("Missing cost gap owners")
    paths = owner_links(out, owners)
    callers, alternatives = {}, {}

    for name in ("parser-callers", "parser-jumps", "parser-site-paths"):
        direct = name == "parser-callers"
        index = callers if direct else alternatives
        for r in iter_rows(out / (name + ".csv")):
            i = r["record"]
            if i not in gaps:
                continue
            if (i in index or r["owner" if direct else "sampled"] != owners[i]["owner"]
                    or r["samples"] != owners[i]["samples"]
                    or (not direct and callers.get(i, {}).get("status") != "unverified")):
                raise ValueError(f"{i}: inconsistent gap caller in {name}")
            index[i] = r

    hints = transfer_hints(out)
    rows, seen = [], Counter()
    for i, g in gaps.items():
        r, link, call = owners[i], paths[i], callers.get(i, {})
        if any(g[k] != r[k] for k in (*COST_FIELDS, "owner")):
            raise ValueError(f"{i}: inconsistent cost gap")
        seen[g["status"]] += int(r["samples"])
        path, evidence = link["counted_path"], link["status"]
        if call.get("status") == "direct":
            if call["source_path"]:
                path, evidence = call["source_path"], "direct_source"
            elif call["compatible_path"]:
                path, evidence = call["compatible_path"], "direct"
        elif i in alternatives:
            alt = alternatives[i]
            if "kind" in alt:
                if alt["source_path"] or alt["compatible_path"]:
                    path, evidence = alt["source_path"] or alt["compatible_path"], alt["kind"]
            elif alt["status"] == "single" and alt["compatible_path"]:
                path, evidence = alt["compatible_path"], "jump"

        transfer = ("", "", "")
        if "transfer" in g["no_counter"].split() and r["context_function"] and r["context_site"]:
            key = r["fixture"], r["storage"], r["phase"], r["operation"], r["context_function"], r["context_site"]
            possible = [t for t in hints[key] if (t[0] == "other_owner") == (t[1] != r["owner"])]
            if possible:
                transfer = possible[0] if len(possible) == 1 else ("ambiguous", "", "")
        rows.append((i, *(r[k] for k in COST_FIELDS), g["status"], g["no_caller"], g["no_counter"],
                     r["evidence"], r["owner"], link["object"], r["operation"], r["path"], r["context_site"],
                     call.get("status", ""),
                     call.get("caller", ""), evidence, path, *transfer, r["samples"], r["estimated_ns"]))
    if seen != totals:
        raise ValueError("Cost gap samples differ from coverage")
    save(out / "cost-gaps.csv", "record fixture storage boundary phase status no_caller no_counter evidence owner "
         "object operation path site caller_status caller path_evidence counted_path transfer_hint counter_owner counter_pc "
         "samples estimated_ns", sorted(rows, key=lambda row: -float(row[-1])))
    return dict(totals)


def cost_groups(out, prepared, filename, caller, columns):
    """Include the prepared boundary only for the phase measured with prepared input."""
    groups = defaultdict(Counter)
    for r in iter_rows(out / filename):
        key = r["fixture"], r["storage"]
        phases = ("snapshot", "prepared") if r["phase"] == prepared[key] else ("snapshot",)
        for boundary in phases:
            groups[*key, boundary, r["phase"], r[caller]].update({k: int(r[k]) for k in columns})
    return groups


def caller_sites(out, name):
    sites = {}
    owners = (name,) if isinstance(name, str) else name
    for r in iter_rows(out / "parser-callers.csv"):
        if r["owner"] in owners:
            if r["record"] in sites:
                raise ValueError(f"{name}: duplicate caller record")
            sites[r["record"]] = r
    return sites


def verified_caller(sites, row, name, *, physical=False):
    record = row["record"]
    site = sites.pop(record, None)
    if site:
        if (any(site[k] != row[k] for k in (*COST_FIELDS, "samples"))
                or int(site["address"], 16) != int(row["owner_pc"], 16)):
            raise ValueError(f"{record}: inconsistent {name} caller")
        if site["status"] == "direct":
            return site["caller" if physical else "caller_function"]
    return ""


def cost_status(totals, samples, caller, observed):
    if not samples:
        totals["unsampled_groups"] += 1
        return "unsampled"
    status = "no_caller" if not caller else "no_counter" if not observed else "matched"
    totals[status] += samples
    return status


HLS_EVENT_READERS = ("mpd_hls_read_media_event_batch", "mpd_hls_read_master_event_batch",
                     "mpd_hls_read_media_event_line")
HLS_EVENT_STAGES = ("delimiter", "trim", "line", "tag", "classify", "reader")


def hls_event_stage(path):
    """Keep tag lookup separate from event construction and line framing."""
    if "tag_kind" in path:
        return "tag"
    if HLS_TRIM_HELPER in path or "mpd_trim_utf8" in path:
        return "trim"
    if "mpd_find_either_byte" in path:
        return "delimiter"
    if "mpd_hls_next_line_utf8" in path:
        return "line"
    if any(f in path for f in ("classify_event", "classify_line", "classify_media_line")):
        return "classify"
    return "reader"


def hls_event_costs(out, prepared):
    """Join line and tag counters to the reader that actually processed those events."""
    groups = defaultdict(Counter)
    for r in iter_rows(out / "calls.csv"):
        scope = r["fixture"], r["storage"], r["phase"]
        if r["callee"] in HLS_EVENT_READERS:
            groups[*scope, r["callee"]]["calls"] += int(r["calls"])
        elif r["owner"] in HLS_EVENT_READERS and r["callee"] == "tag_kind":
            groups[*scope, r["owner"]]["dispatch"] += int(r["calls"])
    line_fields = ("lines", "body_bytes", "kept", "kept_bytes", "trim", *HLS_LF_FIELDS)
    for filename, mapping in (("hls-lines.csv", {k: k for k in line_fields}),
                              ("hls-tags.csv", {"tags": "calls", "tag_bytes": "input_bytes", "extinf": "extinf"})):
        for r in iter_rows(out / filename):
            if r["owner"] in HLS_EVENT_READERS:
                scope = r["fixture"], r["storage"], r["phase"], r["owner"]
                groups[scope].update({k: int(r[v]) for k, v in mapping.items()})

    counters = defaultdict(Counter)
    for (name, mode, phase, reader), c in groups.items():
        c["uris"] = c["kept"] - c["tags"]
        c["uri_bytes"] = c["kept_bytes"] - c["tag_bytes"]
        if (c["calls"] <= 0 or c["dispatch"] != c["tags"]
                or not 0 <= c["extinf"] <= c["tags"] <= c["kept"] <= c["lines"]
                or not c["tags"] <= c["tag_bytes"] <= c["kept_bytes"] <= c["body_bytes"]
                or c["uri_bytes"] < c["uris"] or not 0 <= c["trim"] <= c["lines"]
                or bool(c["tags"]) != bool(c["tag_bytes"]) or bool(c["uris"]) != bool(c["uri_bytes"])
                or (reader == "mpd_hls_read_media_event_line" and c["lines"] != c["calls"])):
            raise ValueError(f"{name} {mode} {phase} {reader}: inconsistent HLS event counts")
        counters[name, mode, "snapshot", phase, reader] = c
        if prepared[name, mode] == phase:
            counters[name, mode, "prepared", phase, reader] = c

    fields = ("calls", *line_fields, "tags", "tag_bytes", "extinf", "uris", "uri_bytes")
    return reader_costs(out, "hls-event-costs.csv", HLS_EVENT_READERS, counters, fields,
                        HLS_EVENT_STAGES, hls_event_stage)


HLS_MEDIA_READERS = ("measure_media_events", "read_events")
HLS_MEDIA_FIELDS = ("calls", "segments", "segment_bytes", "parts", "part_bytes", "extinf", "extinf_bytes")
HLS_MEDIA_STAGES = {
    "measure_run": "run", "measure_segment_run": "run", "measure_part_run": "run",
    "append_segment": "segment", "supersede_parts": "segment", "append_part": "part", "read_part_fields": "part",
    "append_compact_row": "store", "hls_compact_append": "store",
    "read_extinf": "duration", "read_extinf_fraction": "duration",
    "read_range": "range", "finish_implicit_range": "range", "hls_read_map_range": "range",
    "read_key": "key", "measure_key": "key", "read_map": "map",
    "read_auxiliary": "metadata", "read_declaration": "metadata", "measure_date_range": "metadata",
    "hls_read_snapshot_with_decimal": "metadata",
    "resolve_row": "url", "resolve_row_full": "url", "resolve": "url", "resolve_packed_row": "url",
    "measure_row_url": "url", "measure_segment_uri": "url", "measure_media_uri": "url",
    "measure_packed_meta_url": "url", "hls_resolve_stored_url": "url", "hls_packed_observe": "url",
}


def hls_media_costs(out, prepared):
    """Keep distinct sizing passes in the work counts. Samples identify the reader and phase."""
    sizing, playback = HLS_MEDIA_READERS
    work, ids, seen = defaultdict(Counter), defaultdict(list), set()

    def key(r, reader, path):
        if path.split(" > ")[-1] != reader:
            raise ValueError(f"{path}: inconsistent HLS media reader")
        return r["fixture"], r["storage"], r["phase"], reader, path

    for r in iter_rows(out / "calls.csv"):
        owner, callee = r["owner"], r["callee"]
        if callee in HLS_MEDIA_READERS:
            group = key(r, callee, r["path"])
            identity = (*group[:3], r["id"])
            if identity in seen:
                raise ValueError(f"{group}: duplicate media reader call")
            seen.add(identity)
            ids[group].append(r["id"])
            work[group]["calls"] += int(r["calls"])
        if owner in HLS_MEDIA_READERS and callee in ("measure_run", "append_compact_row", "read_extinf_fraction"):
            group = key(r, owner, r["path"].removesuffix(" > " + callee))
            work[group][callee] += int(r["calls"])
    for r in iter_rows(out / "hls-run-sizing.csv"):
        if r["owner"] != sizing or not r["path"].endswith(" > measure_run"):
            raise ValueError("Unexpected HLS sizing path")
        group = key(r, sizing, r["path"].removesuffix(" > measure_run"))
        for kind in ("segment", "part"):
            work[group][kind + "s"] += int(r[kind])
            work[group][kind + "_bytes"] += int(r[kind + "_bytes"])
    for r in iter_rows(out / "hls-live-rows.csv"):
        if r["owner"] != playback or r["kind"] not in ("segment", "part"):
            raise ValueError("Unexpected HLS playback path")
        group = key(r, playback, r["path"])
        work[group][r["kind"] + "s"] += int(r["rows"])
        work[group][r["kind"] + "_bytes"] += int(r["uri_bytes"])
    for r in iter_rows(out / "hls-durations.csv"):
        if r["owner"] in HLS_MEDIA_READERS:
            group = key(r, r["owner"], r["path"])
            work[group].update(extinf=int(r["calls"]), extinf_bytes=int(r["input_bytes"]), digit=int(r["digit"]))

    paths, counters = [], defaultdict(Counter)
    for group, c in sorted(work.items()):
        name, mode, phase, reader, path = group
        rows = c["segments"] + c["parts"]
        if (not c["calls"] or c["extinf"] != c["digit"] + c["read_extinf_fraction"]
                or c["measure_run"] != (rows if reader == sizing else 0)
                or c["append_compact_row"] != (rows if reader == playback else 0)):
            raise ValueError(f"{group}: inconsistent HLS media work")
        paths.append((*group[:-1], *(c[k] for k in HLS_MEDIA_FIELDS), " ".join(ids[group]), path))
        c["paths"] = 1
        counters[name, mode, "snapshot", phase, reader].update(c)
        if prepared[name, mode] == phase:
            counters[name, mode, "prepared", phase, reader].update(c)
    save(out / "hls-media-paths.csv", "fixture storage phase reader " + " ".join(HLS_MEDIA_FIELDS)
         + " call_ids path", paths)
    return staged_reader_costs(out, "hls-media-costs.csv", HLS_MEDIA_READERS, counters,
                               ("paths", *HLS_MEDIA_FIELDS), HLS_MEDIA_STAGES)


def reader_costs(out, filename, readers, counters, fields, stages, stage_of, *, separate=(), nested=()):
    """Assign one stage per instruction with inline or direct call evidence for a reader."""
    sites = {}
    for r in iter_rows(out / "parser-callers.csv"):
        if r["status"] == "direct" and r["caller"] in readers:
            if r["record"] in sites:
                raise ValueError(f"{filename}: duplicate reader return site")
            sites[r["record"]] = r
    amounts, records = defaultdict(Counter), defaultdict(list)
    for r in iter_rows(out / "owners.csv"):
        if r["evidence"] != "instruction":
            continue
        path = r["path"].split(" > ")
        site = sites.get(r["record"])
        reader = next((name for name in path if name in readers), "")
        if site:
            if site["owner"] != path[0] or (reader and (site["caller"], reader) not in nested):
                raise ValueError(f"{filename}: conflicting reader return site")
            verified_caller(sites, r, site["owner"])
            # A nested reader already owns this instruction. Verify its caller without charging it twice.
            if not reader:
                reader = site["caller"]
                path.insert(0, site["caller_function"])
        if not reader or any(f in path for f in separate):
            continue
        key = (*(r[k] for k in COST_FIELDS), reader)
        stage = stage_of(path)
        samples, ns = int(r["samples"]), float(r["estimated_ns"])
        amounts[key].update({stage: samples, stage + "_ns": ns, "samples": samples, "estimated_ns": ns})
        records[key].append(r["record"])
    if sites:
        raise ValueError(f"{filename}: unmatched reader return sites")
    return write_reader_costs(out, filename, counters, fields, stages, amounts, records)


def write_reader_costs(out, filename, counters, fields, stages, amounts, records, *, identity=("reader",)):
    rows, totals = [], Counter()
    for key in sorted(counters.keys() | amounts.keys()):
        work, times = counters[key], amounts[key]
        if stages and sum(times[k] for k in stages) != times["samples"]:
            raise ValueError(f"{filename}: inconsistent reader sample count")
        status = cost_status(totals, times["samples"], key[-1], work["calls"])
        rows.append((*key, status, *(work[k] if work["calls"] else "" for k in fields),
                     *(times[k] for k in stages),
                     *(times[k + "_ns"] if times[k] else "" for k in stages),
                     times["samples"], times["estimated_ns"] if times["samples"] else "", " ".join(records[key])))
    save(out / filename, " ".join([*COST_FIELDS, *identity, "status", *fields,
         *(k + "_samples" for k in stages), *(k + "_ns" for k in stages),
         "samples", "estimated_ns", "records"]), rows)
    return dict(totals)


def utf8_costs(out, prepared):
    """Match the general decoder to its owner and account for the HLS media precheck separately."""
    media = "media_utf8_valid"
    decoder = ("vector_loads", "ascii_bytes", "prefix_bytes", "tail_bytes", "scalars", "scalar_bytes",
               "rejected", "remaining_bytes")
    fields = ("calls", "input_bytes", "media_blocks", "media_ascii_bytes", "media_lookahead_bytes", "decoder_bytes",
              *decoder)
    calls, checks = Counter(), Counter()
    groups, counters = defaultdict(Counter), defaultdict(Counter)
    for r in iter_rows(out / "calls.csv"):
        if r["callee"] == media:
            calls[r["fixture"], r["storage"], r["phase"], r["function"]] += int(r["calls"])
    for r in iter_rows(out / "media-validation.csv"):
        key = r["fixture"], r["storage"], r["phase"]
        checks[*key, r["caller"]] += int(r["calls"])
        if r["owner"] != media or r["function"] != media:
            raise ValueError(f"{key}: unexpected media validation owner")
        groups[*key, media].update(media_calls=int(r["calls"]), media_blocks=int(r["blocks64"]),
                                   media_input=int(r["input_bytes"]), media_ascii_bytes=int(r["ascii_bytes"]),
                                   media_lookahead_bytes=int(r["lookahead_bytes"]), media_tail=int(r["tail_bytes"]))
    if calls != checks:
        raise ValueError("Inconsistent media validation callers")
    for r in iter_rows(out / "utf8-validation.csv"):
        key = r["fixture"], r["storage"], r["phase"], r["owner"]
        groups[key].update({k: int(r[k]) for k in ("calls", *decoder)}, decoder_bytes=int(r["input_bytes"]))
    for (name, mode, phase, reader), c in groups.items():
        c["input_bytes"] = c["media_ascii_bytes"] + c["decoder_bytes"]
        if (min(c.values()) < 0 or not c["calls"] or c["rejected"] > c["calls"]
                or not 2 * c["scalars"] <= c["scalar_bytes"] <= 4 * c["scalars"]
                or c["decoder_bytes"] != sum(c[k] for k in
                    ("ascii_bytes", "prefix_bytes", "tail_bytes", "scalar_bytes", "remaining_bytes"))):
            raise ValueError(f"{name} {phase} {reader}: inconsistent decoder work")
        if reader == media and (
                c["media_calls"] != c["calls"] or c["media_tail"] != c["decoder_bytes"]
                or c["media_input"] != c["input_bytes"] or c["media_ascii_bytes"] != 64 * c["media_blocks"]
                or c["media_lookahead_bytes"] > c["decoder_bytes"] or c["media_lookahead_bytes"] % 64
                or c["media_lookahead_bytes"] > c["calls"] * 64):
            raise ValueError(f"{name} {phase}: inconsistent media validation work")
        counters[name, mode, "snapshot", phase, reader] = c
        if prepared[name, mode] == phase:
            counters[name, mode, "prepared", phase, reader] = c

    amounts, records = defaultdict(Counter), defaultdict(list)
    for r in iter_rows(out / "owners.csv"):
        if r["evidence"] != "instruction":
            continue
        path = r["path"].split(" > ")
        if "mpd_utf8_valid" in path:
            stage = "scalar" if "mpd_read_utf8_scalar" in path else "decoder"
        elif any(f in path for f in (media, "mpd_validate_utf8", "mpd_utf8_is_valid", "validate_chars")):
            stage = "wrapper"
        else:
            continue
        if r["owner"] != path[0]:
            raise ValueError(f"{r['record']}: inconsistent UTF-8 owner")
        key = (*(r[k] for k in COST_FIELDS), r["owner"])
        n, ns = int(r["samples"]), float(r["estimated_ns"])
        amounts[key].update({stage: n, stage + "_ns": ns, "samples": n, "estimated_ns": ns})
        records[key].append(r["record"])
    return write_reader_costs(out, "utf8-costs.csv", counters, fields, ("wrapper", "decoder", "scalar"),
                              amounts, records)


XML_SCAN_STAGES = {"validate_chars": "validation", "read_name": "name", "scan_attribute_value": "attribute",
                   "scan_text": "text", "scan_cdata": "cdata", "skip_space": "space", "write_token": "token",
                   "find_pair": "markup", "xml_declaration": "markup", "markup_at": "markup", "scan_open": "open"}


def single_reader_costs(out, prepared, filename, reader, groups, fields, stages, *, separate=()):
    counters = defaultdict(Counter)
    for (name, mode, phase), counts in groups.items():
        counters[name, mode, "snapshot", phase, reader] = counts
        if prepared[name, mode] == phase:
            counters[name, mode, "prepared", phase, reader] = counts

    return staged_reader_costs(out, filename, (reader,), counters, fields, stages, separate=separate)


def staged_reader_costs(out, filename, readers, counters, fields, stages, *, separate=(), nested=()):
    def stage_of(path):
        # A more specific inline helper takes precedence over its caller.
        return next((stages[f] for f in reversed(path) if f in stages), "reader")

    labels = (*dict.fromkeys(stages.values()), "reader")
    return reader_costs(out, filename, readers, counters, fields, labels, stage_of, separate=separate, nested=nested)


HLS_VARIABLE_READER = "mpd_hls_visit_variable_line_utf8"
HLS_VARIABLE_SINKS = ("measure_variable_token", "validate_replay_token", "replay_token", "expand_source_token",
                      "write_variable_token", "found_variable")
HLS_VARIABLE_LINES = ("empty", "definition", "incomplete", "ignored", "attributes", "uri")
HLS_VARIABLE_EVENTS = ("input", *HLS_VARIABLE_LINES, "bare", "colon", "hint", "brace", "absent", "literal",
                       "context", "excluded", "unterminated", "reference", "stopped")
HLS_VARIABLE_FIELDS = ("calls", "input_bytes", "trimmed_bytes", *HLS_VARIABLE_LINES, "definition_bytes",
                       "bare", "colon", "colon_bytes", "hint", "hint_bytes", "brace", "absent", "literal",
                       "context", "context_bytes", "excluded", "unterminated", "reference", "reference_bytes",
                       "stopped", "callbacks", "searches", "searched_bytes")


def hls_variable_lines(out, groups, calls, children, searches):
    """Match variable declarations and references to callback and delimiter records within each visit path."""
    if groups.keys() != calls.keys() or (children.keys() | searches.keys()) - calls.keys():
        raise ValueError("Incomplete HLS variable line calls")
    rows = []
    for key, c in sorted(groups.items()):
        owner, caller, n = calls[key]
        sinks = children.get(key, Counter())
        scan = searches.get(key, Counter())
        trimmed = sum(c[k + "_bytes"] for k in HLS_VARIABLE_LINES)
        if (n <= 0 or c["caller"] != caller or n != c["input"] or n != sum(c[k] for k in HLS_VARIABLE_LINES)
                or c["empty_bytes"] or not n - c["empty"] <= trimmed <= c["input_bytes"]
                or c["incomplete_bytes"] != 13 * c["incomplete"] or c["definition_bytes"] < 14 * c["definition"]
                or c["ignored"] + c["attributes"] != c["bare"] + c["colon"]
                or c["bare"] > c["ignored"] or c["bare_bytes"] < c["bare"] or c["colon_bytes"] < c["colon"]
                or c["bare_bytes"] + c["colon_bytes"] > c["ignored_bytes"] + c["attributes_bytes"]):
            raise ValueError(f"{key}: inconsistent HLS variable input")
        lines = c["attributes"] + c["uri"]
        closing = c["reference"] + c["unterminated"]
        callbacks = c["definition"] + c["incomplete"] + closing
        if (c["hint"] > lines or not c["hint"] <= c["hint_bytes"] <= c["input_bytes"]
                or c["brace"] != c["literal"] + c["excluded"] + closing or c["brace_bytes"] < c["brace"]
                or c["literal_bytes"] or c["excluded_bytes"] or c["stopped_bytes"]
                or not c["excluded"] <= c["context"] <= c["excluded"] + closing
                or (not c["attributes"] and c["context"]) or c["context_bytes"] > c["input_bytes"]
                or c["reference_bytes"] < 3 * c["reference"] or c["stopped"] > c["reference"]
                or c["absent"] + c["unterminated"] + c["stopped"] > lines or c["absent_bytes"] < c["absent"]
                or sinks.total() != callbacks or len(sinks) > 1):
            raise ValueError(f"{key}: inconsistent HLS variable tokens")
        # A reference includes the opening {$, but the closing search starts after both bytes.
        hits = c["colon"] + c["brace"] + c["reference"]
        misses = c["bare"] + c["absent"] + c["unterminated"]
        found = c["colon_bytes"] + c["brace_bytes"] + c["reference_bytes"] - 2 * c["reference"]
        missed = c["bare_bytes"] + c["absent_bytes"] + c["unterminated_bytes"]
        if (scan["search"] != hits + misses or scan["first"] != hits or scan["miss"] != misses
                or scan["second"] or scan["first_bytes"] != found or scan["miss_bytes"] != missed
                or found + missed > c["input_bytes"]):
            raise ValueError(f"{key}: inconsistent HLS variable searches")
        c.update(calls=n, trimmed_bytes=trimmed, callbacks=callbacks, searches=hits + misses, searched_bytes=found + missed)
        rows.append((*key[:4], owner, caller, next(iter(sinks), ""), *(c[f] for f in HLS_VARIABLE_FIELDS), key[-1]))
    save(out / "hls-variable-lines.csv", "fixture storage phase call_id owner caller sink " +
         " ".join(HLS_VARIABLE_FIELDS) + " path", rows)
    return dict(hls_variable_visits=sum(c["calls"] for c in groups.values()),
                hls_variable_references=sum(c["reference"] for c in groups.values()))


def hls_variable_costs(out, prepared):
    groups = defaultdict(Counter)
    for r in iter_rows(out / "hls-variable-lines.csv"):
        groups[r["fixture"], r["storage"], r["phase"]].update({k: int(r[k]) for k in HLS_VARIABLE_FIELDS})
    stages = {"mpd_trim_utf8": "trim", "mpd_find_either_byte": "delimiter", "mpd_match_ascii_prefix": "classify",
              "has_attribute_list": "classify", "is_hex_key": "classify", **dict.fromkeys(HLS_VARIABLE_SINKS, "callback")}
    return single_reader_costs(out, prepared, "hls-variable-costs.csv", HLS_VARIABLE_READER,
                               groups, HLS_VARIABLE_FIELDS, stages)


HLS_EXPANSION_LINE = "read_expansion_line"
HLS_EXPANSION_APPLY = "apply_variable_token"
HLS_EXPANSION_CALLBACKS = ("validate_replay_token", "expand_source_token")
HLS_EXPANSION_READERS = (HLS_EXPANSION_LINE, HLS_EXPANSION_APPLY, *HLS_EXPANSION_CALLBACKS, "replay_token")
HLS_EXPANSION_FIELDS = ("calls", "visits", "slices", "searches", "searched_bytes", "applications", "definitions",
                        "copies", "copied_bytes", "retained", "retained_bytes", "call_ids")


def hls_expansion_costs(out, prepared):
    """Keep replay, source substitution and definition storage tied to their physical calls."""
    line, apply = HLS_EXPANSION_LINE, HLS_EXPANSION_APPLY
    children = {(line, HLS_VARIABLE_READER): "visits", (line, "mpd_hls_next_variable_line_utf8"): "slices",
                (apply, "read_definition"): "definitions",
                **{(name, apply): "applications" for name in HLS_EXPANSION_CALLBACKS}}
    parents, work, groups = {}, defaultdict(Counter), defaultdict(Counter)

    def scope(r):
        return r["fixture"], r["storage"], r["phase"]

    for r in iter_rows(out / "calls.csv"):
        owner, callee = r["owner"], r["callee"]
        field = children.get((owner, callee))
        if not field and callee not in HLS_EXPANSION_READERS:
            continue
        n = int(r["calls"])
        if n <= 0 or r["path"].split(" > ")[-2:] != [owner, callee]:
            raise ValueError(f"{scope(r)}: invalid HLS expansion edge")
        if field:
            parent = r["path"].rsplit(" > ", 1)[0]
            work[*scope(r), r["parent_id"], parent][field] += n
        if callee in HLS_EXPANSION_READERS:
            key = *scope(r), r["id"], r["path"]
            if key in parents:
                raise ValueError(f"{key}: duplicate HLS expansion call")
            parents[key] = callee, n

    for r in iter_rows(out / "transfers.csv"):
        if r["owner"] not in HLS_EXPANSION_READERS or r["function"] not in ("append_replay", "own_source_definition"):
            continue
        key = *scope(r), r["parent_id"], r["path"]
        if (r["operation"] != "memcpy" or r["path"].split(" > ")[-1] != r["owner"]
                or int(r["calls"]) <= 0 or int(r["bytes"]) < int(r["calls"])):
            raise ValueError(f"{key}: invalid HLS expansion copy")
        if r["function"] == "append_replay":
            work[key].update(copies=int(r["calls"]), copied_bytes=int(r["bytes"]))
        else:
            work[key].update(retained=int(r["calls"]), retained_bytes=int(r["bytes"]))

    if work.keys() - parents.keys():
        raise ValueError("Unmatched HLS expansion work")
    ids = defaultdict(list)
    # Each replacement copies the literal prefix and the value. The line can add one final suffix.
    copies_per_call = {"expand_source_token": 2, "replay_token": 2, line: 1}
    for key, (reader, n) in parents.items():
        c = work[key]
        # A playback line may hold several CR-delimited slices. Only the last visit can fail.
        if (not 0 <= c["visits"] - c["slices"] <= n or c["definitions"] > n
                or (reader in HLS_EXPANSION_CALLBACKS and c["applications"] != n)
                or c["retained"] > (2 * n if reader == "expand_source_token" else 0)
                or c["copies"] > copies_per_call.get(reader, 0) * n):
            raise ValueError(f"{key}: inconsistent HLS expansion counts")
        group = *key[:3], reader
        groups[group].update(c, calls=n)
        ids[group].append(key[3])

    for r in iter_rows(out / "delimiter-search.csv"):
        if r["owner"] == line:
            groups[*scope(r), line].update(searches=int(r["searches"]), searched_bytes=int(r["consumed_bytes"]))

    counters = defaultdict(Counter)
    for key, c in groups.items():
        name, mode, phase, reader = key
        if not c["calls"] or not 0 <= c["searches"] <= c["calls"] or c["searched_bytes"] < c["searches"]:
            raise ValueError(f"{key}: inconsistent HLS line searches")
        c["call_ids"] = " ".join(sorted(ids[key], key=int))
        counters[name, mode, "snapshot", phase, reader] = c
        if prepared[name, mode] == phase:
            counters[name, mode, "prepared", phase, reader] = c
    stages = {"mpd_find_either_byte": "delimiter", "mpd_hls_next_variable_line_utf8": "slice",
              HLS_VARIABLE_READER: "visit", "find_variable": "lookup", "mpd_match_ascii_prefix": "lookup",
              "read_definition": "definition", "append_replay": "copy", "own_source_definition": "copy"}
    return staged_reader_costs(out, "hls-expansion-costs.csv", HLS_EXPANSION_READERS, counters,
                               HLS_EXPANSION_FIELDS, stages, nested={(name, apply) for name in HLS_EXPANSION_CALLBACKS})


XML_CONTROL_READERS = ("mpd_find_dash_xml_control_utf8", "dash_check_c0_cleanup")
XML_CONTROL_EVENTS = ("invalid", "empty", "input", "group", "low", "mask", "block", "tail", "found", "miss")
XML_CLEANUP_EVENTS = ("input", "known", "block", "clean", "prefix", "ascii", "scalar", "valid", "single",
                      "multiple", "bad_tail", "invalid")
XML_CONTROL_FIELDS = ("calls", "input_bytes", "invalid", "empty", "group", "low", "mask", "block", "vector_bytes",
                      "tail_bytes", "found", "miss", "known_bytes", "consumed_bytes", "ahead_bytes", "unused_bytes",
                      "clean", "prefix_bytes", "ascii", "scalar", "scalar_bytes", "valid", "single", "multiple",
                      "bad_tail", "suffix_bytes", "invalid_bytes")


def xml_control_scans(out, searches, checks, entries):
    """Reconcile the search and cleanup passes with their respective calls, retaining retries."""
    search, cleanup = XML_CONTROL_READERS
    rows = []
    for reader, groups in ((search, searches), (cleanup, checks)):
        calls = entries[reader]
        if groups.keys() != calls.keys():
            raise ValueError(f"{reader}: missing XML control calls")
        for key, c in sorted(groups.items()):
            owner, caller, n = calls[key]
            size = c["input_bytes"]
            if n <= 0 or c["caller"] != caller or c["block_bytes"] != c["block"] * 16:
                raise ValueError(f"{key}: inconsistent XML control reader")
            if reader == search:
                consumed = c["found_bytes"] + c["miss_bytes"]
                loaded = c["group_bytes"] + c["block_bytes"] + c["tail_bytes"]
                if (n != c["input"] + c["empty"] + c["invalid"] or c["empty_bytes"] or c["invalid_bytes"]
                        or c["input"] != c["found"] + c["miss"] or c["found_bytes"] < c["found"]
                        or c["miss_bytes"] < c["miss"] or not c["miss"] <= c["tail"] <= c["input"]
                        or c["group_bytes"] != 64 * c["group"] or c["low_bytes"] != 64 * c["low"]
                        or c["low"] > c["group"] or c["mask_bytes"] != 16 * c["mask"]
                        or not c["low"] <= c["mask"] <= 4 * c["low"]
                        or 4 * c["low"] - c["mask"] > 3 * c["found"]
                        or not consumed <= loaded <= size or loaded - consumed > 63 * c["found"]):
                    raise ValueError(f"{key}: inconsistent XML control search")
                c.update(known_bytes=c["found_bytes"], consumed_bytes=consumed, ahead_bytes=loaded - consumed,
                         unused_bytes=size - loaded)
            else:
                consumed = c["clean_bytes"] + c["prefix_bytes"] + c["ascii"] + c["scalar_bytes"]
                suffix = c["multiple_bytes"] + c["bad_tail_bytes"]
                complete = c["valid_bytes"] + c["single_bytes"]
                multiple = c["multiple"] + c["bad_tail"]
                if (n != c["input"] or n != c["known"] or not n <= c["known_bytes"] <= size
                        or c["block"] != c["clean"] + c["prefix"] or c["clean_bytes"] != 16 * c["clean"]
                        or c["prefix_bytes"] > 15 * c["prefix"] or c["ascii_bytes"] != c["ascii"]
                        or not 2 * c["scalar"] <= c["scalar_bytes"] <= 4 * c["scalar"]
                        or n != c["valid"] + c["single"] + multiple + c["invalid"]
                        or not c["valid"] + c["single"] <= complete <= consumed - 2 * multiple
                        or (not c["invalid"] and c["known_bytes"] > consumed) or c["invalid_bytes"] < c["invalid"]
                        or (not multiple and not c["invalid"] and complete != consumed)
                        or c["ascii"] < c["valid"] + c["single"] + 2 * multiple
                        or consumed + suffix + c["invalid_bytes"] != size):
                    raise ValueError(f"{key}: inconsistent XML cleanup scan")
                c.update(consumed_bytes=consumed, suffix_bytes=suffix)
            c.update(calls=n, vector_bytes=c["group_bytes"] + c["block_bytes"])
            rows.append((*key[:4], owner, caller, reader, *(c[f] for f in XML_CONTROL_FIELDS), key[-1]))
    save(out / "xml-controls.csv", "fixture storage phase call_id owner caller reader " +
         " ".join(XML_CONTROL_FIELDS) + " path", rows)
    return dict(xml_control_searches=sum(c["calls"] for c in searches.values()),
                xml_cleanup_checks=sum(c["calls"] for c in checks.values()))


def xml_control_costs(out, prepared):
    counters = cost_groups(out, prepared, "xml-controls.csv", "reader", XML_CONTROL_FIELDS)
    stages = {"removed_mask": "mask", "mpd_read_utf8_scalar": "decode", "mpd_utf8_valid": "decode"}
    return staged_reader_costs(out, "xml-control-costs.csv", XML_CONTROL_READERS, counters, XML_CONTROL_FIELDS, stages)


def xml_scan_costs(out, prepared):
    """Relate scan_xml samples to the actual work, including resumed token scans."""
    groups = defaultdict(Counter)
    for r in iter_rows(out / "calls.csv"):
        key = r["fixture"], r["storage"], r["phase"]
        if r["callee"] == "scan_xml":
            groups[key]["calls"] += int(r["calls"])
            if r["owner"] == "mpd_scan_dash_xml_utf8_resume":
                groups[key]["chunk_calls"] += int(r["calls"])
        elif r["owner"] == "scan_xml":
            groups[key][r["callee"]] += int(r["calls"])

    tables = (
        ("utf8-validation", "scan_xml", {"validations": "calls", "input_bytes": "input_bytes"}),
        ("xml-names", "read_name", {"names": "calls", "ascii": "ascii", "unicode": "unicode_bytes"}),
        ("xml-attributes", "scan_xml", {"attributes": "calls", "searches": "searches", "attribute_bytes": "body_bytes"}),
        ("xml-assignments", "scan_xml", {"attempts": "attempts", "accepted": "accepted"}),
        ("xml-text", "scan_text", {"texts": "calls", "text_bytes": "body_bytes"}),
        ("xml-text", "scan_cdata", {"cdatas": "calls", "cdata_bytes": "body_bytes"}),
    )
    for filename, owner, columns in tables:
        for r in iter_rows(out / (filename + ".csv")):
            if r["owner"] == owner:
                group = groups[r["fixture"], r["storage"], r["phase"]]
                group.update({k: int(r[v]) for k, v in columns.items()})

    for (name, mode, phase), c in groups.items():
        c["name_bytes"] = c["ascii"] + c["unicode"]
        if (c["calls"] <= 0 or not 0 <= c["validations"] <= c["calls"]
                or not 0 <= c["chunk_calls"] <= c["calls"] or c["read_name"] != c["names"]
                or not 0 <= c["searches"] <= c["attributes"] <= c["attempts"] <= c["names"]
                or c["attributes"] != c["accepted"] or c["texts"] != c["scan_text"]
                or c["cdatas"] != c["scan_cdata"]):
            raise ValueError(f"{name} {mode} {phase}: inconsistent XML scanner counts")
    fields = ("calls", "chunk_calls", "validations", "input_bytes", "names", "name_bytes", "attributes",
              "searches", "attribute_bytes", "texts", "text_bytes", "cdatas", "cdata_bytes", "find_pair", "xml_declaration")
    return single_reader_costs(out, prepared, "xml-scan-costs.csv", "scan_xml", groups, fields, XML_SCAN_STAGES)


XML_RESOLUTION_STAGES = {
    "dash_xml_check_nesting": "nesting", "split_qname": "qname", "dash_element_kind": "element",
    "has_previous_attribute": "duplicate", "distinct_large_attributes": "duplicate",
    "resolve_prefix": "namespace", "find_namespace": "namespace", "classify_uri": "namespace",
    "contains_reference": "reference", "contains_long_reference": "reference", "reference_in_value": "reference",
    "resolve_dash_xml_names": "resolution",
}
XML_VALUE_STAGES = {
    "next_scalar_utf8": "scalar", "utf8_scalar_width": "scalar", "read_reference": "entity",
    "take_entity": "entity", "read_character_reference": "entity",
}


def xml_resolution_costs(out, prepared):
    """Keep the resolver and the exported value validator separate, even for calls through the PLT."""
    resolver, validator = "resolve_xml_names", "mpd_validate_dash_xml_value_utf8"
    names, values = defaultdict(Counter), defaultdict(Counter)

    def scope(row):
        return row["fixture"], row["storage"], row["phase"]

    for r in iter_rows(out / "calls.csv"):
        owner, callee, count = r["owner"], r["callee"], int(r["calls"])
        if callee == resolver:
            names[scope(r)]["calls"] += count
        if owner == resolver:
            names[scope(r)][callee] += count
        if callee == validator:
            values[scope(r)]["calls"] += count
        if owner == validator and callee == "next_scalar_utf8":
            values[scope(r)]["scalar_calls"] += count
    for r in iter_rows(out / "xml-qnames.csv"):
        if r["caller"] == "resolve_dash_xml_names":
            names[scope(r)].update(names=int(r["calls"]), name_bytes=int(r["input_bytes"]),
                                   prefixed=int(r["prefixed"]), rejected=int(r["rejected"]))
    for r in iter_rows(out / "xml-references.csv"):
        if r["caller"] == resolver:
            names[scope(r)].update(reference_scans=int(r["calls"]), reference_bytes=int(r["input_bytes"]),
                                   long_scans=int(r["long"]), checked=int(r["checked"]),
                                   checked_bytes=int(r["checked_bytes"]))
    for r in iter_rows(out / "xml-values.csv"):
        if r["owner"] == validator:
            values[scope(r)].update(inputs=int(r["calls"]), input_bytes=int(r["input_bytes"]),
                                    scalars=int(r["scalars"]), entities=int(r["entities"]), invalid=int(r["invalid"]))
    for key, c in names.items():
        v = values.get(key, Counter())
        c["prefix_lookups"] = c["resolve_prefix"]
        if (not c["calls"] or c["split_qname"] != c["names"] or c["contains_long_reference"] != c["long_scans"]
                or c[validator] != c["checked"] or c["checked"] > v["calls"] or c["checked_bytes"] > v["input_bytes"]
                or (c["checked"] == v["calls"] and c["checked_bytes"] != v["input_bytes"])):
            raise ValueError(f"{key}: inconsistent XML resolution work")
    for key, c in values.items():
        if (not c["calls"] or c["calls"] != c["inputs"] or c["scalar_calls"] != c["scalars"] + c["invalid"]
                or c["entities"] > c["scalars"]):
            raise ValueError(f"{key}: inconsistent XML value validation work")

    name_fields = ("calls", "names", "name_bytes", "prefixed", "rejected", "prefix_lookups", "reference_scans",
                   "reference_bytes", "long_scans", "checked", "checked_bytes")
    value_fields = ("calls", "input_bytes", "scalars", "entities", "invalid")
    return dict(names=single_reader_costs(out, prepared, "xml-resolution-costs.csv", resolver, names, name_fields,
                                          XML_RESOLUTION_STAGES, separate=(validator,)),
                values=single_reader_costs(out, prepared, "xml-value-costs.csv", validator, values, value_fields,
                                           XML_VALUE_STAGES))


HLS_SNAPSHOT_UNIT = "hls-c/hls-snapshot.c.o"
HLS_SNAPSHOT_ENTRIES = ("hls_read_snapshot_with_decimal", "mpd_read_hls_snapshot_tag_utf8")
HLS_SNAPSHOT_TAGS = {"start": "START", "session": "SESSION-DATA", "date": "DATERANGE", "control": "SERVER-CONTROL",
                     "info": "PART-INF", "hint": "PRELOAD-HINT", "report": "RENDITION-REPORT",
                     "part": "PART", "skip": "SKIP", "deferred": "SKIP"}
HLS_SNAPSHOT_EVENTS = ("invalid", "media", "master", "unrelated", "bare", "header", "unknown", *HLS_SNAPSHOT_TAGS)
HLS_SNAPSHOT_FIELDS = ("calls", "input_bytes", "invalid", "media", "master", "unrelated", "unrelated_bytes",
                       "bare", "bare_bytes", "header", "header_bytes", "value_bytes", "searches", "searched_bytes",
                       "unknown", *HLS_SNAPSHOT_TAGS, "part_bytes", "skip_bytes", "deferred_bytes")


def hls_snapshot_tags(out, groups, calls, children, searches):
    """Check each HLS tag dispatch against colon searches and child readers on the same path."""
    if groups.keys() != calls.keys() or (children.keys() | searches.keys()) - calls.keys():
        raise ValueError("Incomplete HLS snapshot calls")
    rows = []
    for key, c in sorted(groups.items()):
        owner, caller, n = calls[key]
        child = children.get(key, Counter())
        scan = searches.get(key, Counter())
        valid = c["media"] + c["master"]
        size = c["media_bytes"] + c["master_bytes"]
        known = sum(c[k] for k in HLS_SNAPSHOT_TAGS)
        headers = sum((8 + len(tag)) * c[k] for k, tag in HLS_SNAPSHOT_TAGS.items())
        values = c["unknown_bytes"] + sum(c[k + "_bytes"] for k in HLS_SNAPSHOT_TAGS)
        # A leading PART: needs neither a delimiter search nor a second tag lookup.
        found = c["header"] - c["part"]
        looked = c["header_bytes"] - 12 * c["part"] - 7 * found
        missed = c["bare_bytes"] - 7 * c["bare"]
        if (owner not in HLS_SNAPSHOT_ENTRIES or caller != owner or c["caller"] != caller or n <= 0
                or n != valid + c["invalid"] or c["invalid_bytes"] or valid != c["unrelated"] + c["bare"] + c["header"]
                or size != c["unrelated_bytes"] + c["bare_bytes"] + c["header_bytes"] + values
                or c["header"] != c["unknown"] + known or c["header_bytes"] < headers + 8 * c["unknown"]
                or (not c["unknown"] and c["header_bytes"] != headers) or c["session"] > c["master"]
                or known - c["start"] - c["session"] > c["media"]
                or (owner == HLS_SNAPSHOT_ENTRIES[0] and c["master"])
                or (owner == HLS_SNAPSHOT_ENTRIES[1] and c["deferred"])
                or c["part"] != child["part"] or c["skip"] != child["skip"]
                or scan["search"] != found + c["bare"] or scan["first"] != found or scan["second"]
                or scan["first_bytes"] != looked or scan["miss"] + scan["final_miss"] != c["bare"]
                or missed < 0 or scan["miss_bytes"] + scan["final_miss_bytes"] != missed
                or scan["search_bytes"] != looked + missed + values - c["part_bytes"]):
            raise ValueError(f"{key}: inconsistent HLS snapshot dispatch")
        c.update(calls=n, input_bytes=size, value_bytes=values, searches=scan["search"], searched_bytes=looked + missed)
        rows.append((*key[:4], owner, *(c[f] for f in HLS_SNAPSHOT_FIELDS), key[-1]))
    save(out / "hls-snapshot-tags.csv", "fixture storage phase call_id entry " + " ".join(HLS_SNAPSHOT_FIELDS) +
         " path", rows)
    return dict(hls_snapshot_tags=sum(n for _, _, n in calls.values()))


def hls_snapshot_costs(out, prepared):
    """DASH has its own read_snapshot. Only records in the HLS object can contribute."""
    counters = cost_groups(out, prepared, "hls-snapshot-tags.csv", "entry", HLS_SNAPSHOT_FIELDS)
    owners = {r["record"]: r for r in iter_rows(out / "owners.csv")
              if r["evidence"] == "instruction" and r["owner"] in ("read_snapshot", *HLS_SNAPSHOT_ENTRIES)}
    links = owner_links(out, owners)
    sites = caller_sites(out, "read_snapshot")
    amounts, records = defaultdict(Counter), defaultdict(list)
    for i, r in owners.items():
        if links[i]["object"] != HLS_SNAPSHOT_UNIT:
            continue
        path = r["path"].split(" > ")
        if r["owner"] != path[0]:
            raise ValueError(f"{i}: inconsistent HLS snapshot owner")
        entry = r["owner"]
        if entry == "read_snapshot":
            site = sites.get(i)
            entry = verified_caller(sites, r, "HLS snapshot", physical=True)
            if entry and (entry not in HLS_SNAPSHOT_ENTRIES or site["caller_object"] != HLS_SNAPSHOT_UNIT):
                raise ValueError(f"{i}: unexpected HLS snapshot caller")
        stage = ("delimiter" if "mpd_find_either_byte" in path else "tag" if "read_tag" in path else
                 "prefix" if "mpd_match_ascii_prefix" in path or "mpd_bytes_equal_short" in path else
                 "reader" if "read_snapshot" in path else "entry")
        key = (*(r[k] for k in COST_FIELDS), entry)
        n, ns = int(r["samples"]), float(r["estimated_ns"])
        amounts[key].update({stage: n, stage + "_ns": ns, "samples": n, "estimated_ns": ns})
        records[key].append(i)
    return write_reader_costs(out, "hls-snapshot-costs.csv", counters, HLS_SNAPSHOT_FIELDS,
                              ("entry", "prefix", "delimiter", "tag", "reader"), amounts, records, identity=("entry",))

def hls_part_costs(out, prepared):
    """Distinguish leading fields from the general attribute lexer on LL-HLS parts."""
    fields = ("calls", "input_bytes", "full", "partial", "fallback", "rest_bytes", "lexer_calls",
              "accepted", "empty", "miss")
    groups = defaultdict(Counter)
    for r in iter_rows(out / "hls-part-fields.csv"):
        key = r["fixture"], r["storage"], r["phase"]
        groups[key].update({k: int(r[k]) for k in fields})
    stages = {"read_part_leading_fields": "leading", HLS_LEXER: "attribute",
              "mpd_hls_next_attribute_with_key": "attribute", "yes_flag": "flags",
              "mpd_hls_has_map_byterange_utf8": "range", "hls_read_decimal_fields_short_fraction": "duration"}
    return single_reader_costs(out, prepared, "hls-part-costs.csv", "read_part", groups, fields, stages)


HLS_APPEND_STAGES = {
    "hls_equal_urls": "url", "hls_equal_bytes": "url", "mpd_bytes_equal": "url", "row_url": "url",
    "hls_compact_extend_run": "extend", "hls_compact_extend_shape": "extend",
    "hls_compact_metadata_matches": "metadata", "hls_compact_extend_geometry": "geometry",
    "hls_compact_run_geometry": "geometry", "hls_compact_start_run": "start",
}


def hls_append_costs(out, prepared):
    """Match committed rows to the run decisions made when storing them."""
    reader = "hls_compact_append"
    groups = defaultdict(Counter)
    for r in iter_rows(out / "hls-live-rows.csv"):
        n = int(r["commit"])
        if n:
            groups[r["fixture"], r["storage"], r["phase"]][r["kind"] + "s"] += n
    for r in iter_rows(out / "hls-run-metadata.csv"):
        if r["owner"] == reader:
            c = groups[r["fixture"], r["storage"], r["phase"]]
            c.update({k: int(r[k]) for k in ("first", "duration", "checks", "same_segment", "same_part")},
                     calls=int(r["rows"]), segment_checks=int(r["segment"]), part_checks=int(r["part"]))
    for key, c in groups.items():
        if (not c["calls"] or c["calls"] != c["segments"] + c["parts"]
                or c["calls"] != c["first"] + c["duration"] + c["checks"]
                or c["checks"] != c["segment_checks"] + c["part_checks"]
                or any(not 0 <= c["same_" + k] <= c[k + "_checks"] <= c[k + "s"] for k in ("segment", "part"))):
            raise ValueError(f"{key}: compact HLS commits disagree with run decisions")
        c["geometry_attempts"] = c["same_segment"] + c["same_part"]
    fields = ("calls", "segments", "parts", "first", "duration", "checks", "segment_checks", "part_checks",
              "geometry_attempts")
    return single_reader_costs(out, prepared, "hls-append-costs.csv", reader, groups, fields, HLS_APPEND_STAGES)


def url_cache_costs(out, prepared):
    """Reconcile cache probes by call site before pooling the reader's instruction samples."""
    reader = "find_url_reference"
    fields = ("hits", "misses", "probes", "length_skips", "pointer_hits", "comparisons", "short", "long",
              "input_bytes", "different", "common_prefix_bytes")
    long_fields = ("input_bytes", "loaded_bytes", "overlap_bytes", "unused_bytes")
    calls, lookups = Counter(), Counter()
    groups = defaultdict(Counter)
    for r in iter_rows(out / "calls.csv"):
        if r["callee"] == reader:
            calls[r["fixture"], r["storage"], r["phase"], r["function"]] += int(r["calls"])
    for r in iter_rows(out / "url-cache.csv"):
        key = r["fixture"], r["storage"], r["phase"]
        if r["owner"] != reader:
            raise ValueError(f"{key}: unexpected URL cache owner")
        lookups[*key, r["caller"]] += int(r["lookups"])
        groups[key].update({k: int(r[k]) for k in fields}, calls=int(r["lookups"]))
    if calls != lookups:
        raise ValueError("URL cache lookups disagree with reader calls")
    for r in iter_rows(out / "byte-equality.csv"):
        if r["owner"] == reader:
            c = groups[r["fixture"], r["storage"], r["phase"]]
            c.update({"long_" + k: int(r[k]) for k in long_fields}, long_calls=int(r["calls"]))
    counters = defaultdict(Counter)
    for (name, mode, phase), c in groups.items():
        short_bytes = c["input_bytes"] - c["long_input_bytes"]
        if (not c["calls"] or c["long_calls"] != c["long"] or not c["short"] <= short_bytes <= 15 * c["short"]
                or c["long_loaded_bytes"] - c["long_overlap_bytes"] + c["long_unused_bytes"] != c["long_input_bytes"]):
            raise ValueError(f"{name} {phase}: inconsistent URL cache comparison work")
        counters[name, mode, "snapshot", phase, reader] = c
        if prepared[name, mode] == phase:
            counters[name, mode, "prepared", phase, reader] = c

    def stage_of(path):
        # A long comparison can use the short helper for its final bytes.
        if "mpd_bytes_equal_long" in path:
            return "long"
        if "mpd_bytes_equal_short" in path:
            return "short"
        return "dispatch" if "mpd_bytes_equal" in path else "reader"

    return reader_costs(out, "url-cache-costs.csv", (reader,), counters,
                        ("calls", *fields, *("long_" + k for k in long_fields)),
                        ("short", "long", "dispatch", "reader"), stage_of)


URL_MARKER_READER = "mpd_url_first_path_marker_block"
URL_MARKERS = ("query", "fragment", "slash", "colon", "escape")
URL_MARKER_EVENTS = ("input", "block", "first", "later", "tail", *URL_MARKERS)
URL_MARKER_FIELDS = ("calls", "input_bytes", "block", "loaded_bytes", "prefix_bytes", "lookahead_bytes",
                     "first", "later", "tail", "tail_bytes", "remaining_bytes", *URL_MARKERS)
URL_SCHEME_READER = "scheme_length"
URL_NAMES = ("end", "stop", "http", "https", "other")
URL_SCHEME_EVENTS = ("input", "short", "initial", "remaining", *URL_NAMES)
URL_SCHEME_FIELDS = ("calls", "input_bytes", "short", "initial", *URL_NAMES, "name_bytes", "examined_bytes",
                     "unexamined_bytes")


def url_markers(out, groups, calls, expected):
    """The scalar caller rechecks the delimiter, even if it occurs in the first load."""
    if groups.keys() != calls.keys():
        raise ValueError("Incomplete URL marker calls")
    actual = Counter()
    rows = []
    for key, c in sorted(groups.items()):
        owner, caller, n = calls[key]
        hits = c["first"] + c["later"]
        prefix = 16 * (c["block"] - hits) + c["first_bytes"] + c["later_bytes"]
        ahead = c["block_bytes"] - prefix - hits
        rest = c["tail_bytes"] + sum(c[k + "_bytes"] for k in URL_MARKERS)
        if (n <= 0 or n != c["input"] or n != hits + c["tail"] or hits != sum(c[k] for k in URL_MARKERS)
                or c["input_bytes"] < 64 * n or c["block"] < hits + c["later"] + 4 * c["tail"]
                or c["block_bytes"] != 16 * c["block"] or c["input_bytes"] != prefix + rest
                or any(c[k + "_bytes"] > 15 * c[k] for k in ("first", "later", "tail"))
                or any(c[k + "_bytes"] < c[k] for k in URL_MARKERS) or rest < hits + ahead
                or c["caller"] != caller):
            raise ValueError(f"{key}: inconsistent URL marker work")
        if caller == "mpd_url_flat_relative_tail_scan":
            path = key[-1].removesuffix(" > " + URL_MARKER_READER)
            actual[*key[:3], path, "long"] += n
            actual[*key[:3], path, "long_bytes"] += c["input_bytes"]
            actual[*key[:3], path, "prefix_bytes"] += prefix
        c.update(calls=n, loaded_bytes=c["block_bytes"], prefix_bytes=prefix, lookahead_bytes=ahead,
                 remaining_bytes=rest)
        rows.append((*key[:4], owner, caller, *(c[f] for f in URL_MARKER_FIELDS), key[-1]))
    # Scalar builds have no vector calls and always report a zero prefix.
    if (groups or any(n for k, n in expected.items() if k[-1] == "prefix_bytes")) and expected != actual:
        raise ValueError("URL marker loads disagree with long flat paths")
    save(out / "url-markers.csv", "fixture storage phase call_id owner caller " + " ".join(URL_MARKER_FIELDS) +
         " path", rows)
    return dict(url_marker_reads=sum(n for _, _, n in calls.values()))


def url_schemes(out, groups, calls):
    """Count inspected positions including the first character outside a candidate scheme."""
    if groups.keys() != calls.keys():
        raise ValueError("Incomplete URL scheme calls")
    rows = []
    for key, c in sorted(groups.items()):
        owner, caller, n = calls[key]
        names = sum(c[k + "_bytes"] for k in URL_NAMES)
        stops = c["remaining"] - c["end"]
        examined = c["initial"] + names + stops
        if (n <= 0 or n != c["input"] or n != c["short"] + c["initial"] + c["remaining"]
                or c["remaining"] != sum(c[k] for k in URL_NAMES) or c["remaining_bytes"] < stops
                or c["short_bytes"] > c["short"] or c["initial_bytes"] < 2 * c["initial"]
                or c["end_bytes"] < 2 * c["end"] or c["http_bytes"] != 4 * c["http"]
                or c["https_bytes"] != 5 * c["https"] or c["other_bytes"] < c["other"]
                or c["stop_bytes"] < c["stop"] or c["caller"] != caller
                or c["input_bytes"] != c["short_bytes"] + c["initial_bytes"] + names + c["remaining_bytes"]):
            raise ValueError(f"{key}: inconsistent URL scheme work")
        c.update(calls=n, name_bytes=names, examined_bytes=examined, unexamined_bytes=c["input_bytes"] - examined)
        rows.append((*key[:4], owner, caller, *(c[f] for f in URL_SCHEME_FIELDS), key[-1]))
    save(out / "url-schemes.csv", "fixture storage phase call_id owner caller " + " ".join(URL_SCHEME_FIELDS) +
         " path", rows)
    return dict(url_scheme_reads=sum(n for _, _, n in calls.values()))


def caller_costs(out, prepared, name, reader, fields, source_file, *, physical=False):
    """Join by immediate source or physical caller even when Release has inlined the reader."""
    identity = "owner" if physical else "caller"
    groups = cost_groups(out, prepared, source_file, identity, fields)
    sites = caller_sites(out, reader)
    amounts, records = defaultdict(Counter), defaultdict(list)
    for r in iter_rows(out / "owners.csv"):
        path = r["path"].split(" > ")
        if r["evidence"] != "instruction" or reader not in path:
            continue
        index = path.index(reader)
        if index:
            caller = path[0] if physical else path[index - 1]
        else:
            caller = verified_caller(sites, r, reader, physical=physical)
        source = "inline" if index else "direct" if caller else "unresolved"
        key = (*(r[k] for k in COST_FIELDS), caller)
        n, ns = int(r["samples"]), float(r["estimated_ns"])
        amounts[key].update({source: n, source + "_ns": ns, "samples": n, "estimated_ns": ns})
        records[key].append(r["record"])
    if sites:
        raise ValueError(f"Unmatched {name} caller records")
    return write_reader_costs(out, f"{name}-costs.csv", groups, fields, ("inline", "direct", "unresolved"),
                              amounts, records, identity=(identity,))


def url_marker_costs(out, prepared):
    return caller_costs(out, prepared, "url-marker", URL_MARKER_READER, URL_MARKER_FIELDS, "url-markers.csv")


def url_scheme_costs(out, prepared):
    return caller_costs(out, prepared, "url-scheme", URL_SCHEME_READER, URL_SCHEME_FIELDS, "url-schemes.csv")

URL_RESOLVERS = ("mpd_url_resolve_from_base_shared", "mpd_url_resolve_first_from_base_shared")
URL_RESOLVER_STAGES = {
    "valid_reference": "validation", "trim": "validation",
    "mpd_url_flat_relative_tail_scan": "flat", "mpd_url_first_path_marker_block": "flat",
    "scheme_length": "scheme", "mpd_matching_prefix": "scheme",
    "relative_path_end": "path", "split_url": "path", "trim_relative_dots": "path",
    "path_features": "features", "write_literal": "write", "write_escaped_tail": "write", "resolve": "fallback",
}


def url_resolver_costs(out, prepared):
    """Retain the two physical callers of the inline shared-base resolver."""
    phases, counters = defaultdict(Counter), defaultdict(Counter)
    for r in iter_rows(out / "calls.csv"):
        key = r["fixture"], r["storage"], r["phase"]
        if r["callee"] in URL_RESOLVERS:
            phases[*key, r["callee"]]["calls"] += int(r["calls"])
        if r["owner"] in URL_RESOLVERS and r["callee"] == "mpd_url_flat_relative_tail_scan":
            phases[*key, r["owner"]]["scans"] += int(r["calls"])
    fields = ("input_bytes", "consumed_bytes", "remaining_bytes", "vector_prefix_bytes", "scalar_bytes",
              "end", "query", "fragment", "slash", "colon", "escape", "borrow", "reject")
    for r in iter_rows(out / "url-paths.csv"):
        if r["caller"] == "resolve_from_base_shared":
            key = r["fixture"], r["storage"], r["phase"], r["resolver"]
            phases[key].update({k: int(r[k]) for k in fields}, observed=int(r["calls"]))
    for (name, mode, phase, reader), c in phases.items():
        if (not c["calls"] or c["scans"] > c["calls"] or c["scans"] != c["observed"]
                or c["borrow"] + c["reject"] != c["scans"]):
            raise ValueError(f"{name} {phase} {reader}: URL scans disagree with resolver calls")
        counters[name, mode, "snapshot", phase, reader] = c
        if prepared[name, mode] == phase:
            counters[name, mode, "prepared", phase, reader] = c
    return staged_reader_costs(out, "url-resolver-costs.csv", URL_RESOLVERS, counters,
                               ("calls", "scans", *fields), URL_RESOLVER_STAGES)


HLS_TOKEN_READERS = ("hls_packed_token_read", "hls_packed_store_variable")
HLS_TOKEN_FIELDS = ("call_ids", "calls", "token_calls", "hex_calls", "base64url_calls", "token_bytes",
                    "rejected", "stored_bytes", "invalid_layout", "copied_bytes")


def hls_token_counters(out, prepared):
    """Keep probes and writes distinct even when both belong to the same delta seed."""
    _, variable = HLS_TOKEN_READERS
    groups, sites = defaultdict(Counter), defaultdict(list)
    for r in iter_rows(out / "calls.csv"):
        if r["callee"] in HLS_TOKEN_READERS:
            key = r["fixture"], r["storage"], r["phase"], r["callee"], r["function"]
            if r["path"].split(" > ")[-1] != r["callee"] or r["id"] in sites[key]:
                raise ValueError(f"{key}: inconsistent HLS token call")
            sites[key].append(r["id"])
            groups[key]["calls"] += int(r["calls"])
    actions = {"hls_packed_observe": "probe", "hls_packed_store": "write"}
    for r in iter_rows(out / "hls-url-tokens.csv"):
        key = r["fixture"], r["storage"], r["phase"], r["owner"], r["caller"]
        if (r["owner"] not in HLS_TOKEN_READERS or r["action"] != actions.get(r["caller"])
                or r["alphabet"] not in ("hex", "base64url")
                or (r["owner"] == variable and r["alphabet"] != "base64url")):
            raise ValueError(f"{key}: inconsistent HLS token source")
        calls = int(r["calls"])
        groups[key].update({r["alphabet"] + "_calls": calls}, token_calls=calls, token_bytes=int(r["input_bytes"]),
                           rejected=int(r["rejected"]), accepted=int(r["accepted"]), stored_bytes=int(r["stored_bytes"]))
    for r in iter_rows(out / "hls-variable-storage.csv"):
        key = r["fixture"], r["storage"], r["phase"], r["owner"], r["caller"]
        if key[3:] != (variable, "hls_packed_store"):
            raise ValueError(f"{key}: inconsistent variable storage caller")
        groups[key].update({k: int(r[k]) for k in ("rows", "invalid_layout", "invalid_token", "written",
                                                    "copied_bytes", "packed_bytes")})
    counters = defaultdict(Counter)
    for key, counts in groups.items():
        name, mode, phase, reader, caller = key
        if (not counts["calls"] or counts["calls"] != counts["token_calls"] + counts["invalid_layout"]
                or counts["accepted"] + counts["rejected"] != counts["token_calls"]
                or (reader == variable and (counts["rows"] != counts["calls"] or counts["written"] != counts["accepted"]
                    or counts["invalid_token"] != counts["rejected"] or counts["packed_bytes"] != counts["stored_bytes"]))):
            raise ValueError(f"{key}: token costs disagree with calls or variable storage")
        counts["call_ids"] = " ".join(sites[key])
        counters[name, mode, "snapshot", phase, reader, caller] = counts
        if prepared[name, mode] == phase:
            counters[name, mode, "prepared", phase, reader, caller] = counts
    return counters


def hls_token_stage(path):
    if "hls_packed_hex_read" in path:
        return "hex"
    if "mpd_url_base64url_pack16" in path:
        return "pack"
    if "mpd_url_base64url_scan" in path or "mpd_url_base64url_read" in path:
        return "scan"
    if any(f in path for f in ("hls_packed_split_left_literal", "hls_equal_bytes", "mpd_bytes_equal")):
        return "literal"
    return "layout" if "hls_packed_store_variable" in path else "reader"


def hls_token_costs(out, prepared):
    """Require the source caller of the token reader to assign a sample to a probe or write."""
    counters = hls_token_counters(out, prepared)
    sites = caller_sites(out, HLS_TOKEN_READERS)
    amounts, records = defaultdict(Counter), defaultdict(list)
    for r in iter_rows(out / "owners.csv"):
        if r["evidence"] != "instruction":
            continue
        path = r["path"].split(" > ")
        reader = next((f for f in path if f in HLS_TOKEN_READERS), "")
        if not reader:
            continue
        i = path.index(reader)
        if i:
            caller = path[i - 1]
        else:
            if r["record"] in sites and sites[r["record"]]["owner"] != reader:
                raise ValueError(f"{reader}: mismatched HLS token owner")
            caller = verified_caller(sites, r, reader)
        key = (*(r[k] for k in COST_FIELDS), reader, caller)
        stage = hls_token_stage(path[i:])
        samples, ns = int(r["samples"]), float(r["estimated_ns"])
        amounts[key].update({stage: samples, stage + "_ns": ns, "samples": samples, "estimated_ns": ns})
        records[key].append(r["record"])
    if sites:
        raise ValueError("Unmatched HLS token return sites")
    return write_reader_costs(out, "hls-token-costs.csv", counters, HLS_TOKEN_FIELDS,
                              ("hex", "scan", "pack", "literal", "layout", "reader"), amounts, records,
                              identity=("reader", "caller"))


def hls_probe_costs(out, prepared):
    """Split HLS URL sizing by source caller, including helpers shared with DASH."""
    probe, numeric = "hls_packed_observe", "mpd_url_numeric_next"
    groups, records = defaultdict(Counter), defaultdict(list)

    def add(row, caller, function, count):
        key = row["fixture"], row["storage"]
        phase = row["phase"]
        groups[*key, "snapshot", phase, caller, function]["calls"] += count
        if phase == prepared[key]:
            groups[*key, "prepared", phase, caller, function]["calls"] += count

    for r in iter_rows(out / "calls.csv"):
        if r["callee"] == probe or (r["owner"] == probe and r["callee"] != numeric):
            add(r, r["function"], r["callee"], int(r["calls"]))
    for r in iter_rows(out / "numeric-rules.csv"):
        if r["caller"] == probe:
            add(r, probe, numeric, int(r["rows"]))

    sites = {}
    for r in iter_rows(out / "parser-callers.csv"):
        if r["status"] == "direct" and (r["caller"] == probe or r["caller_function"] == probe):
            if r["record"] in sites:
                raise ValueError("Duplicate HLS probe caller")
            sites[r["record"]] = r
    entries = caller_sites(out, probe)
    if sites.keys() & entries.keys():
        raise ValueError("Conflicting HLS probe callers")
    sites.update(entries)
    for r in iter_rows(out / "owners.csv"):
        if r["evidence"] != "instruction":
            continue
        path = r["path"].split(" > ")
        site = sites.get(r["record"])
        if not site and probe not in path:
            continue
        if site and site["owner"] != path[0]:
            raise ValueError("Mismatched HLS probe function")
        outer = verified_caller(sites, r, probe)
        i = path.index(probe) if probe in path else 0
        # Charge inline setup to its enclosing operation. A numeric literal and
        # the URL head both use mpd_matching_prefix, with different callers.
        if path[i] == probe and i + 1 < len(path) and path[i + 1] != "hls_packed_account_url":
            i += 1
        if path[i] == numeric and i + 1 < len(path) and path[i + 1] in ("mpd_matching_prefix", "mpd_url_numeric_read"):
            i += 1
        caller = path[i - 1] if i else outer
        key = (*(r[k] for k in COST_FIELDS), caller, path[i])
        evidence = "inline_samples" if i else "return_samples" if caller else "unresolved_samples"
        count = int(r["samples"])
        groups[key].update({evidence: count, "samples": count, "estimated_ns": float(r["estimated_ns"])})
        records[key].append(r["record"])
    if sites:
        raise ValueError("Unmatched HLS probe caller records")

    rows, totals = [], Counter()
    for key, counts in sorted(groups.items()):
        measured = counts["samples"]
        status = cost_status(totals, measured, key[-2], counts["calls"])
        rows.append((*key, status, counts["calls"] or "", counts["inline_samples"], counts["return_samples"],
                     counts["unresolved_samples"], measured, counts["estimated_ns"] if measured else "",
                     " ".join(records[key])))
    save(out / "hls-url-costs.csv", " ".join(COST_FIELDS) + " caller function status calls inline_samples "
         "return_samples unresolved_samples samples estimated_ns records", rows)
    return dict(totals)


def hls_run_costs(out, prepared):
    """Keep row preparation separate from the shared run calculation, including inline frames."""
    name = "measure_run"
    readers = ("measure_segment_run", "measure_part_run")
    columns = ["segment", "part", "stable"]
    groups = cost_groups(out, prepared, "hls-run-sizing.csv", "function", columns)
    sites = caller_sites(out, name)
    records = defaultdict(list)
    for r in iter_rows(out / "owners.csv"):
        if r["evidence"] != "instruction":
            continue
        path = r["path"].split(" > ")
        if name in path:
            pos = path.index(name)
            reader = path[pos - 1] if pos else verified_caller(sites, r, name)
            stage = "run"
        else:
            reader = next((f for f in reversed(path) if f in readers), "")
            if not reader:
                continue
            stage = "setup"
        key = (*(r[k] for k in COST_FIELDS), reader)
        groups[key][stage + "_samples"] += int(r["samples"])
        groups[key][stage + "_ns"] += float(r["estimated_ns"])
        records[key].append(r["record"])
    if sites:
        raise ValueError("Unmatched HLS run caller records")

    rows, totals = [], Counter()
    for key, c in sorted(groups.items()):
        measured = c["setup_samples"] + c["run_samples"]
        observed = c["segment"] + c["part"]
        status = cost_status(totals, measured, key[-1], observed)
        rows.append((*key, status, *(c[f] if observed else "" for f in columns),
                     c["setup_samples"], c["run_samples"], measured,
                     c["setup_ns"] if c["setup_samples"] else "", c["run_ns"] if c["run_samples"] else "",
                     c["setup_ns"] + c["run_ns"] if measured else "", " ".join(records[key])))
    save(out / "hls-run-costs.csv", " ".join(COST_FIELDS + ["function", "status"] + columns) +
         " setup_samples run_samples samples setup_ns run_ns estimated_ns records", rows)
    return dict(totals)


DELIMITER_BLOCKS = ("searches", "no_vector", "one", "two", "three", "four", "longer", "longer_loads",
                    "vector_loads", "with_tail")
HLS_LF_FIELDS = tuple("lf_" + k for k in (*DELIMITER_BLOCKS, "scalar_bytes", "loaded_bytes", "lookahead_bytes",
                                         "overlap_bytes"))


def delimiter_metrics(key, counts):
    """Check search outcomes and load depths at the physical site and for each logical line reader."""
    def size(op):
        return counts[op + "_bytes"]

    hits = counts["first"] + counts["second"]
    misses = counts["miss"] + counts["final_miss"]
    consumed = size("first") + size("second") + size("miss") + size("final_miss")
    loaded = size("vector") + size("scalar")
    if (not counts["search"] or counts["search"] != hits + misses
            or counts["search"] != counts["ahead"] + counts["scalar"] + counts["final_miss"]
            or not counts["final_miss"] <= counts["overlap"] <= counts["vector"]
            or size("overlap") > 15 * counts["overlap"]
            or counts["ahead"] > min(hits, counts["vector"])
            or size("ahead") > 15 * counts["ahead"]
            or (counts["vector"] and size("scalar") > 15 * counts["scalar"])
            or consumed > size("search") or hits > consumed
            or loaded != consumed + size("ahead") + size("overlap")):
        raise ValueError(f"{key}: incomplete delimiter search")
    search = (counts["search"], counts["first"], counts["second"], misses,
              size("search"), consumed, counts["vector"], size("scalar"), loaded, size("ahead"),
              size("overlap"))
    depths = [counts[f"depth{i}"] for i in range(1, 5)]
    without = counts["search"] - sum(depths) - counts["longer"]
    with_tail = counts["scalar"] - without
    longer, extra = divmod(size("longer"), 16)
    if (not 0 <= without <= counts["scalar"] or extra or longer < 5 * counts["longer"]
            or any(size(f"depth{i}") != 16 * i * n for i, n in enumerate(depths, 1))
            or sum(i * n for i, n in enumerate(depths, 1)) + longer != counts["vector"]):
        raise ValueError(f"{key}: inconsistent delimiter blocks")
    blocks = (counts["search"], without, *depths, counts["longer"], longer, counts["vector"], with_tail)
    return search, blocks


def delimiter_costs(out, prepared):
    """Join sampled instructions to counted searches by immediate source caller."""
    name = "mpd_find_either_byte"
    columns = list(DELIMITER_BLOCKS)
    groups = cost_groups(out, prepared, "delimiter-blocks.csv", "caller", columns)
    records = defaultdict(list)
    sites = caller_sites(out, name)

    for r in iter_rows(out / "owners.csv"):
        path = r["path"].split(" > ")
        if r["evidence"] != "instruction" or path[-1] != name:
            continue
        record = r["record"]
        caller = path[-2] if len(path) > 1 else ""
        evidence = "inline_samples"
        if not caller:
            caller = verified_caller(sites, r, "delimiter")
            evidence = "return_samples" if caller else "unresolved_samples"
        key = (*(r[k] for k in COST_FIELDS), caller)
        count = int(r["samples"])
        groups[key].update({evidence: count, "samples": count, "estimated_ns": float(r["estimated_ns"])})
        records[key].append(record)
    if sites:
        raise ValueError("Unmatched delimiter caller records")

    result, totals = [], Counter()
    for key, counts in sorted(groups.items()):
        measured = counts["samples"]
        status = cost_status(totals, measured, key[-1], counts["searches"])
        values = [counts[k] if counts["searches"] else "" for k in columns]
        result.append((*key, status, *values, counts["inline_samples"], counts["return_samples"],
                       counts["unresolved_samples"], measured, counts["estimated_ns"] if measured else "",
                       " ".join(records[key])))
    save(out / "delimiter-costs.csv", " ".join(COST_FIELDS + ["caller", "status"] + columns) +
         " inline_samples return_samples unresolved_samples samples estimated_ns records", result)
    return dict(totals)


def hls_lines(out, groups, entries):
    """Reconcile the raw body, CR removal and UTF-8 trimming with each owner's LF searches."""
    rows = []
    direct_reader = "mpd_hls_read_media_event_line"
    calls, helpers = entries[direct_reader], entries[HLS_TRIM_HELPER]
    direct_counts = {k: v["input"] for k, v in groups.items() if k[-1] == direct_reader}
    if direct_counts != calls:
        raise ValueError("Direct HLS lines disagree with parser calls")
    if helpers != Counter({k: v["helper_calls"] for k, v in groups.items()}):
        raise ValueError("HLS trim helper calls disagree with line reads")
    for key, counts in sorted(groups.items()):
        direct = key[-1] == direct_reader
        lf, final = counts["find_first"], counts["find_miss"] + counts["find_final_miss"]
        consumed = sum(counts["find_" + k + "_bytes"] for k in ("first", "miss", "final_miss"))
        raw = counts["input_bytes"]
        dropped = counts["empty"] + counts["blank"]
        simple = counts["plain"] + counts["stripped"]
        simple_bytes = counts["plain_bytes"] + counts["stripped_bytes"]
        removed = counts["cr"] + counts["blank_bytes"] + counts["left_bytes"] + counts["right_bytes"]
        searches = Counter({k.removeprefix("find_"): n for k, n in counts.items() if k.startswith("find_")})
        if direct:
            if searches:
                raise ValueError(f"{key}: a single HLS line cannot have an LF search")
            loads = (0,) * len(HLS_LF_FIELDS)
        else:
            if lf + final != counts["input"] or consumed != raw + lf:
                raise ValueError(f"{key}: HLS line count or size disagrees with delimiter searches")
            search, blocks = delimiter_metrics(key, searches)
            loads = (*blocks, *search[-4:])
        if (not counts["input"] or counts["empty_bytes"] or counts["input"] != dropped + counts["kept"]
                or counts["input"] != counts["empty"] + simple + counts["trim"]
                or counts["trim"] != counts["blank"] + counts["left"] or counts["left"] != counts["right"]
                or counts["cr_bytes"] != counts["cr"]
                or not counts["stripped"] <= counts["cr"] <= counts["stripped"] + counts["trim"]
                or any(counts[k + "_bytes"] < counts[k] for k in ("plain", "stripped", "blank", "trim", "kept"))
                or counts["kept_bytes"] < simple_bytes + counts["left"]
                or raw != counts["kept_bytes"] + removed or raw != simple_bytes + counts["trim_bytes"] + counts["cr"]
                or counts["find_second"] or counts["find_search"] != lf + final):
            raise ValueError(f"{key}: inconsistent HLS line boundaries")
        rows.append((*key, counts["input"], raw, "" if direct else lf, "" if direct else final, counts["plain"],
                     counts["stripped"], counts["trim"], counts["cr"], counts["empty"], dropped,
                     counts["blank_bytes"], counts["kept"], counts["kept_bytes"], counts["left_bytes"],
                     counts["right_bytes"], counts["helper_calls"], *loads))
    save(out / "hls-lines.csv", "fixture storage phase caller owner lines body_bytes lf final plain cr trim cr_bytes "
         "empty dropped dropped_bytes kept kept_bytes leading trailing helper_calls " + " ".join(HLS_LF_FIELDS), rows)
    return dict(hls_lines=sum(r[5] for r in rows), hls_trim_calls=sum(r[11] for r in rows),
                hls_kept_bytes=sum(r[17] for r in rows))


def xml_assignments(out, groups):
    """Reconcile the syntax preceding each attribute value with the independent scans."""
    expected, actual = Counter(), Counter()
    rows = []
    quotes = ("single", "double")
    forms = tuple(f"{style}_{quote}" for style in ("one", "long", "spaced") for quote in quotes)
    for key, counts in sorted(groups.items()):
        if key[-1] == "attribute":
            for quote in quotes:
                actual[key[:4], quote] += counts[quote]
        if key[-1] != "assignment":
            continue
        prefix = sum(counts[k + "_bytes"] for k in forms)
        accepted = sum(counts[k] for k in forms)
        names = counts["before"]
        blanks = counts["before_bytes"] + counts["after_bytes"]
        consumed = counts["input_bytes"] + blanks + counts["after"] + accepted
        if (not counts["input"] or counts["input"] != names + counts["invalid"]
                or names != counts["no_equal"] + counts["after"]
                or counts["after"] != counts["no_quote"] + accepted
                or consumed != prefix + counts["no_equal_bytes"] + counts["no_quote_bytes"]
                or counts["invalid_bytes"] or counts["input_bytes"] < names
                or counts["no_equal_bytes"] < counts["no_equal"]
                or counts["no_quote_bytes"] < 2 * counts["no_quote"]
                or blanks < counts["spaced_single"] + counts["spaced_double"]
                or any(counts[k + "_bytes"] != 3 * counts[k] for k in forms[:2])
                or any(counts[k + "_bytes"] < 4 * counts[k] for k in forms[2:])):
            raise ValueError(f"{key}: incomplete XML attribute assignment")
        for quote in quotes:
            expected[key[:4], quote] += sum(counts[k] for k in forms if k.endswith(quote))
        rows.append((*key[:-1], counts["input"], counts["input_bytes"], counts["before_bytes"],
                     counts["after_bytes"], counts["invalid"], counts["no_equal"], counts["no_quote"],
                     accepted, prefix, *(counts[k] for k in forms)))
    if expected != actual:
        raise ValueError(f"XML assignment quotes disagree: {expected - actual}, {actual - expected}")
    save(out / "xml-assignments.csv", "fixture storage phase owner function caller attempts name_bytes "
         "before_bytes after_bytes invalid no_equal no_quote accepted prefix_bytes " + " ".join(forms), rows)
    return dict(assignment_attempts=sum(r[6] for r in rows), assignment_prefix_bytes=sum(r[14] for r in rows))


def xml_attributes(out, groups):
    """Match value lengths, immediate exits and the searches launched after the first byte."""
    expected, actual = Counter(), Counter()
    rows = []
    for key, counts in sorted(groups.items()):
        if key[-1] == "delimiter" and key[5] == "scan_attribute_value":
            actual[key[:4], "quote"] += counts["first"]
            actual[key[:4], "less"] += counts["second"]
            actual[key[:4], "end"] += counts["miss"] + counts["final_miss"]
            actual[key[:4], "input"] += counts["search_bytes"]
            actual[key[:4], "body"] += sum(counts[k + "_bytes"] for k in ("first", "second", "miss", "final_miss"))
            continue
        if key[-1] != "attribute":
            continue
        calls = counts["single"] + counts["double"]
        early = ("empty", "invalid", "truncated")
        stops = ("quote", "less", "end")
        searched = sum(counts[k] for k in stops)
        body = sum(counts[k + "_bytes"] for k in stops)
        remaining = counts["single_bytes"] + counts["double_bytes"] - sum(counts[k + "_bytes"] for k in early)
        if (not calls or calls != searched + sum(counts[k] for k in early)
                or counts["truncated_bytes"] or any(counts[k + "_bytes"] < counts[k] for k in early[:2] + stops)
                or remaining < body + counts["quote"] + counts["less"]
                or searched != sum(counts[k] for k in ATTRIBUTE_LENGTHS)
                or body != sum(counts[k + "_bytes"] for k in ATTRIBUTE_LENGTHS)
                or any(not lo * counts[k] <= counts[k + "_bytes"] <= hi * counts[k]
                       for k, (lo, hi) in ATTRIBUTE_LENGTHS.items())):
            raise ValueError(f"{key}: incomplete XML attribute scan")
        for k in stops:
            expected[key[:4], k] += counts[k]
        # The delimiter search skips the first value byte and consumes a terminator on a hit.
        expected[key[:4], "input"] += remaining - searched
        expected[key[:4], "body"] += body - counts["end"]
        rows.append((*key[:-1], calls, searched, body, counts["single"], counts["double"],
                     *(counts[k] for k in early + stops),
                     *(v for k in ATTRIBUTE_LENGTHS for v in (counts[k], counts[k + "_bytes"]))))
    if expected != actual:
        raise ValueError(f"XML attribute searches disagree: {expected - actual}, {actual - expected}")
    columns = " ".join(f"{k} {k}_bytes" for k in ATTRIBUTE_LENGTHS)
    save(out / "xml-attributes.csv", "fixture storage phase owner function caller calls searches body_bytes "
         "single double empty invalid truncated quote less end " + columns, rows)
    return dict(attribute_scans=sum(r[6] for r in rows), attribute_searches=sum(r[7] for r in rows),
                attribute_body_bytes=sum(r[8] for r in rows))


COMPACT_OWNERS = {"measure_run": "measure", "hls_compact_append": "append"}


HLS_GEOMETRY_READER = "hls_compact_extend_geometry"
HLS_GEOMETRY_TYPES = ("simple_segment", "simple_part", "ranged_segment", "ranged_part", "periodic_part")
HLS_GEOMETRY_FAILURES = ("bad_step", "overflow", "range", "sequence", "part")
HLS_GEOMETRY_EVENTS = (*HLS_GEOMETRY_TYPES, "same", "changed", "period", "division", "first_step",
                       *HLS_GEOMETRY_FAILURES, "extend")
HLS_GEOMETRY_FIELDS = ("calls", *HLS_GEOMETRY_EVENTS, "rejected")


def hls_geometry(out, groups, adjustments, entries, compact):
    """Match geometry to run metadata and preserve every physical call site."""
    calls = entries[HLS_GEOMETRY_READER]
    if groups.keys() != calls.keys():
        raise ValueError("Incomplete HLS geometry calls")
    totals, rows = defaultdict(Counter), []
    for key, c in sorted(groups.items()):
        owner, caller, n = calls[key]
        simple = c["simple_segment"] + c["simple_part"]
        parts = c["ranged_part"] + c["periodic_part"]
        projected = c["ranged_segment"] + parts
        failures = sum(c[f] for f in HLS_GEOMETRY_FAILURES)
        if (owner not in COMPACT_OWNERS or caller != c["caller"] or n <= 0 or n != simple + projected
                or simple != c["same"] + c["changed"] or projected != c["extend"] + failures
                or not c["bad_step"] <= c["first_step"] <= projected or not c["period"] <= c["division"] <= parts):
            raise ValueError(f"{key}: inconsistent HLS geometry")
        if owner == "measure_run":
            sizing = entries["sizing"].get(entries["geometry_parent"][key])
            is_segment = c["simple_segment"] + c["ranged_segment"] == n
            if (not sizing or (sizing[1] == "measure_segment_run") != is_segment
                    or (not is_segment and c["simple_part"] + parts != n)):
                raise ValueError(f"{key}: inconsistent HLS geometry parent")
        c.update(calls=n, rejected=c["changed"] + failures)
        totals[*key[:3], owner].update({k: c[k] for k in HLS_GEOMETRY_FIELDS})
        rows.append((*key[:4], owner, caller, *(c[f] for f in HLS_GEOMETRY_FIELDS), key[-1]))
    for key, c in adjustments.items():
        sizing = entries["sizing"].get(key)
        if not sizing or c.total() > sizing[2] or (c["skipped"] and sizing[1] != "measure_segment_run"):
            raise ValueError(f"{key}: unexpected HLS geometry adjustment")
        totals[*key[:3], "measure_run"].update(c)
    if totals.keys() - compact.keys():
        raise ValueError("Missing HLS geometry metadata")
    summary = []
    for key, m in sorted(compact.items()):
        c = totals[key]
        segments = c["simple_segment"] + c["ranged_segment"]
        parts = c["simple_part"] + c["ranged_part"] + c["periodic_part"]
        if (segments + c["skipped"] < m["same_segment"] or parts < m["same_part"]
                or c["skipped"] > m["same_segment"]
                or c["repeat"] + c["skipped"] > m["same_segment"] + m["same_part"]
                or c["calls"] + c["skipped"] != m["same_segment"] + m["same_part"] + c["repeat"]):
            raise ValueError(f"{key}: HLS geometry disagrees with metadata")
        summary.append((*key, m["same_segment"], m["same_part"], c["skipped"], c["repeat"],
                        *(c[f] for f in HLS_GEOMETRY_FIELDS)))
    fields = " ".join(HLS_GEOMETRY_FIELDS)
    save(out / "hls-geometry.csv", "fixture storage phase call_id owner caller " + fields + " path", rows)
    save(out / "hls-geometry-totals.csv", "fixture storage phase owner same_segment same_part skipped repeat " + fields,
         summary)
    return dict(geometry_checks=sum(c["calls"] for c in totals.values()),
                geometry_rejections=sum(c["rejected"] for c in totals.values()))


def hls_geometry_costs(out, prepared):
    # The same source helper extends runs during both sizing and storage.
    return caller_costs(out, prepared, "hls-geometry", HLS_GEOMETRY_READER, HLS_GEOMETRY_FIELDS,
                        "hls-geometry.csv", physical=True)

def hls_run_sizing(out, events, calls, compact):
    """Explain segment run decisions and reconcile each call site with the sizing pass."""
    causes = "first implicit ranged unknown variable duration metadata stable".split()
    fields = ["segment", "part", *causes]
    allowed = {k + suffix for k in fields for suffix in ("", "_bytes")}
    if calls.keys() != events.keys():
        raise ValueError("Missing or unexpected HLS run sizing observations")
    totals = defaultdict(Counter)
    rows = []
    for key, c in sorted(events.items()):
        owner, function, n = calls[key]
        kind = {"measure_segment_run": "segment", "measure_part_run": "part"}.get(function)
        if (not kind or not n or c.keys() - allowed or c[kind] != n or c["segment"] + c["part"] != n
                or any(c["segment" + suffix] != sum(c[k + suffix] for k in causes) for suffix in ("", "_bytes"))
                or any(not c[k] and c[k + "_bytes"] for k in fields)):
            raise ValueError(f"{key}: incomplete HLS sizing decisions")
        totals[*key[:3], "measure_run"].update(c)
        rows.append((*key[:-1], owner, function, *(c[f] for f in fields), *(c[f + "_bytes"] for f in fields), key[-1]))
    if totals.keys() != {k for k in compact if k[-1] == "measure_run"}:
        raise ValueError("Missing HLS sizing phase")
    for key, c in totals.items():
        m = compact[key]
        if (c["segment"] + c["part"] != m["measure"] or c["first"] > m["first"]
                or c["unknown"] > m["range"] or c["stable"] > m["same_segment"]
                or c["metadata"] > m["segment"] - m["same_segment"]
                or c["part"] < m["part"] or c["segment"] < m["segment"] + c["first"] + c["unknown"]):
            raise ValueError(f"{key}: HLS sizing disagrees with run metadata")
    save(out / "hls-run-sizing.csv", "fixture storage phase call_id owner function " + " ".join(fields) + " "
         + " ".join(f + "_bytes" for f in fields) + " path", rows)
    return dict(sized_segments=sum(c["segment"] for c in totals.values()),
                sized_parts=sum(c["part"] for c in totals.values()),
                stable_segments=sum(c["stable"] for c in totals.values()))


def compact_metadata(out, events, expected):
    """Reconcile the decision to compare metadata with every row of each compact HLS run."""
    rows = []
    if expected.keys() != events.keys():
        raise ValueError("Missing or unexpected compact HLS run observations")
    fields = "date discontinuity map key flags bitrate same_part same_segment".split()
    skipped = ["first", "range", "duration"]
    for key, counts in sorted(events.items()):
        operation = COMPACT_OWNERS[key[-1]]
        checks = counts["part"] + counts["segment"]
        if (counts.keys() - {operation, "part", "segment", *fields, *skipped}
                or counts[operation] != expected[key]
                or expected[key] != checks + sum(counts[k] for k in skipped)
                or checks != sum(counts[k] for k in fields)
                or counts["same_part"] > counts["part"]
                or counts["same_segment"] + counts["bitrate"] > counts["segment"]
                or counts["duration" if operation == "measure" else "range"]):
            raise ValueError(f"{key}: incomplete compact HLS metadata decisions")
        rows.append((*key, expected[key], *(counts[k] for k in skipped), checks, counts["part"], counts["segment"],
                     *(counts[k] for k in fields)))
    save(out / "hls-run-metadata.csv", "fixture storage phase owner rows first range duration checks part segment "
         + " ".join(fields), rows)
    return dict(compact_rows=sum(r[4] for r in rows), metadata_checks=sum(r[8] for r in rows),
                metadata_equal=sum(r[-2] + r[-1] for r in rows))


def variable_storage(out, groups, transfers, calls):
    """Reconcile the variable URL layout with direct Base64URL writes and both physical copies."""
    observed, copies, expected = Counter(), Counter(), Counter()
    layouts, tokens = [], []
    shapes = ("indexed", "cycle", "table")
    parts = ("head", "literal", "tail", "packed", "blocks", "remainder", "body")
    widths = ("empty", "short", "long")
    sides = ("left", "right")
    names = ("input", "token", *shapes, *parts, *(s + "_" + w for s in sides for w in widths))
    for key, counts in sorted(groups.items()):
        if key[-1] != "split":
            continue
        def size(name):
            return counts[name + "_bytes"]

        n = counts["input"]
        written = sum(counts[k] for k in shapes)
        used = sum(size(k) for k in shapes)
        probed = counts["token"]
        width = size("blocks") + size("remainder")
        failed = size("token") - width
        copied = empty = 0
        fractions = []
        for side in sides:
            zero, short, long = (side + "_" + w for w in widths)
            if (counts[zero] + counts[short] + counts[long] != written or size(zero)
                    or not counts[short] <= size(short) <= 8 * counts[short]
                    or size(long) < 9 * counts[long] or (not counts[long] and size(long))):
                raise ValueError(f"{key}: inconsistent {side} copies")
            empty += counts[zero]
            copied += size(short) + size(long)
            fractions.extend((counts[zero], counts[short], counts[long], size(short) + size(long)))
        if (not n or key[3:5] != ("hls_packed_store_variable", "hls_packed_store_variable")
                or counts.keys() - {name + suffix for name in names for suffix in ("", "_bytes")}
                or not written <= probed <= n or any(counts[k] != written for k in parts)
                or size("input") < used + failed or (n == written and size("input") != used)
                or size("blocks") % 16 or size("blocks") < 16 * written or size("remainder") > 12 * written
                or width % 4 or width > 256 * written or failed % 4
                or not 16 * (probed - written) <= failed <= 256 * (probed - written)
                or width // 4 * 3 != size("packed") or size("body") != size("packed") + copied
                or used != size("head") + size("literal") + size("tail") + width + copied):
            raise ValueError(f"{key}: inconsistent variable URL layout")
        observed[key[:3]] += n
        expected[key[:3], "copies"] += 2 * written
        expected[key[:3], "bytes"] += copied
        expected[key[:3], "empty"] += empty
        layouts.append((*key[:-1], n, size("input"), written, n - probed, probed - written, used,
                        *(counts[k] for k in shapes), size("head"), size("literal"), size("tail"), *fractions,
                        copied, width, size("packed"), size("body")))
        if probed:
            tokens.append((*key[:-1], "base64url", "write", probed, size("token"), written, width, probed - written,
                           failed, size("blocks") // 16, size("remainder"), 0, 0, 0, size("packed")))
    for key, counts in transfers.items():
        if key[3] == "hls_packed_store_variable":
            copies[key[:3], "copies"] += counts["memcpy"]
            copies[key[:3], "bytes"] += counts["memcpy_bytes"]
            copies[key[:3], "empty"] += counts["empty"]
    if observed != calls or copies != expected:
        raise ValueError("Variable URL layout disagrees with direct calls or memory transfers")
    save(out / "hls-variable-storage.csv", "fixture storage phase owner function caller rows input_bytes written "
         "invalid_layout invalid_token written_input_bytes indexed cycle table head_bytes literal_bytes tail_bytes "
         "left_empty left_short left_long left_bytes right_empty right_short right_long right_bytes "
         "copied_bytes token_bytes packed_bytes body_bytes", layouts)
    return tokens


def base64_blocks(out, groups, tokens):
    """Reconcile complete groups with HLS writes and the vector prefix handed to the DASH fallback."""
    offered, packed, rejected = Counter(), Counter(), Counter()
    phases = defaultdict(Counter)
    for row in tokens:
        if row[6:8] == ("base64url", "write"):
            offered[row[:3]] += row[9]
            packed[row[:3]] += row[11]
            rejected[row[:3]] += row[12]
    for key, counts in groups.items():
        if key[-1] == "encode":
            phases[key[:3]].update(counts)
    rows = []
    for key in sorted(phases.keys() | offered.keys()):
        c = phases[key]
        def size(label):
            return c[label + "_bytes"]

        prefix = size("avx32") + size("prefix")
        used = size("avx32") + size("consumed")
        written = size("strict16") + size("strict4")
        short = c["prefix4"] + c["strict4"]
        full = c["prefix16"] + c["strict16"]
        if (any(size(name) != n * c[name] for n in (4, 16, 32)
                for name in (("avx32",) if n == 32 else (f"strict{n}", f"prefix{n}")))
                or c["avx_input"] != c["avx_tail"] or c["avx_tail"] > c["prefix"]
                or size("avx_input") != size("avx32") + size("avx_tail")
                or size("avx_tail") > size("prefix")
                or c["prefix"] != c["consumed"] or c["prefix"] != c["remainder"]
                or size("remainder") > 3 * c["prefix"] or used > prefix
                or size("consumed") != size("prefix16") + size("prefix4") + size("remainder")
                or not packed[key] <= written <= offered[key] - 4 * rejected[key]):
            raise ValueError(f"{key}: Base64URL block widths disagree with consumed input")
        rows.append((*key, prefix, used, size("remainder"), written, c["avx32"], c["prefix16"], c["strict16"],
                     c["prefix4"], c["strict4"], short, 24 * c["avx32"] + 12 * full + 3 * short))
    save(out / "base64url-blocks.csv", "fixture storage phase prefix_bytes prefix_consumed remainder_bytes "
         "strict_bytes prefix32 prefix16 strict16 prefix4 strict4 groups4 stored_bytes", rows)


def packed_tokens(out, events, groups, transfers, entries):
    """Match sizing and storage to actual calls. Count output only for fully accepted tokens."""
    actual, rows = Counter(), []
    expected, variable = entries["hls_packed_token_read"], entries["hls_packed_store_variable"]
    stages = {"hls_packed_observe": "probe", "hls_packed_store": "write"}
    for key, counts in sorted(events.items()):
        caller, alphabet = key[-2:]
        action = stages.get(caller)
        if (not action or alphabet not in ("hex", "base64url")
                or key[3:5] != ("hls_packed_token_read", "hls_packed_token_read")):
            raise ValueError(f"{key}: unknown HLS token reader")
        case = ("unknown", "lower", "upper") if alphabet == "hex" else ()
        unit = 2 if case else 4
        fields = (action, "accepted", "rejected", "blocks", "tail", "stored", *case)
        def size(name):
            return counts[name + "_bytes"]

        calls, accepted = counts[action], counts["accepted"]
        stored = accepted if action == "write" else 0
        output = size("accepted") // unit * (unit - 1) if action == "write" else 0
        if (not calls or counts.keys() - {name + suffix for name in fields for suffix in ("", "_bytes")}
                or calls != accepted + counts["rejected"]
                or size(action) != size("accepted") + size("rejected")
                or any(not 16 * counts[k] <= size(k) <= 256 * counts[k] or size(k) % unit
                       for k in (action, "accepted", "rejected", *case))
                or (case and (sum(counts[k] for k in case) != calls or sum(size(k) for k in case) != size(action)))
                or accepted != counts["blocks"] or accepted != counts["tail"]
                or size("blocks") % 16 or size("blocks") < 16 * accepted
                or size("tail") > (16 - unit) * accepted or size("blocks") + size("tail") != size("accepted")
                or counts["stored"] != stored or size("stored") != output):
            raise ValueError(f"{key}: inconsistent HLS token accounting")
        actual[*key[:3], caller] += calls
        rows.append((*key, action, calls, size(action), accepted, size("accepted"), counts["rejected"],
                     size("rejected"), size("blocks") // 16, size("tail"), counts["unknown"], counts["lower"],
                     counts["upper"], output))
    if expected != actual:
        raise ValueError("Packed HLS token counts disagree with caller records")
    rows.extend(variable_storage(out, groups, transfers, variable))
    rows.sort()
    base64_blocks(out, groups, rows)
    save(out / "hls-url-tokens.csv", "fixture storage phase owner function caller alphabet action calls input_bytes "
         "accepted accepted_bytes rejected rejected_bytes blocks16 tail_bytes unknown lower upper stored_bytes", rows)
    return dict(token_reads=sum(r[8] for r in rows), token_input_bytes=sum(r[9] for r in rows),
                token_stored_bytes=sum(r[-1] for r in rows))


RULE_ENDS = ("invalid", "short", "different", "missing", "width", "mismatch", "extra")
RULE_FIELDS = ("train", "group", "cycle", "constant", "linear", "grouped", "cyclic", "wrong_width", "wrong_value")
RULE_ROWS = ("updated", "single", "pair", "many")


def numeric_rule_row(key, counts):
    """Reconcile the URL bytes, decisions for individual fields and commits of complete rows."""
    def size(op):
        return counts[op + "_bytes"]

    accepted = sum(counts[k] for k in RULE_ROWS)
    rejected = sum(counts[k] for k in RULE_ENDS)
    remaining = sum(size(k) for k in RULE_ENDS)
    literals = size("leading") + size("literal")
    accepted_bytes = sum(size(k) for k in RULE_ROWS)
    numbers = counts["number"]
    if (not counts["input"] or counts["input"] != accepted + rejected
            or counts["text"] != accepted or counts["head"] != accepted
            or counts["leading"] + counts["literal"] != numbers + counts["missing"] + accepted + counts["extra"]
            or not accepted <= counts["leading"] <= counts["input"] - counts["invalid"]
            or numbers != sum(counts[k] for k in RULE_FIELDS)
            or size("number") != sum(size(k) for k in RULE_FIELDS)
            or any(not counts[k] <= size(k) <= 20 * counts[k] for k in RULE_FIELDS)
            or counts["width"] != counts["wrong_width"] or counts["mismatch"] != counts["wrong_value"]
            or size("input") != literals + size("number") + remaining
            or not size("head") <= size("leading") or not size("head") <= size("text") <= literals
            or not accepted <= accepted_bytes - size("text") <= size("number")
            or not accepted_bytes <= min(size("input") - remaining, 1024 * accepted)
            or counts["updated"] + counts["single"] + 2 * counts["pair"] + 3 * counts["many"] > numbers
            or size("extra") < counts["extra"] or size("different") < counts["different"]):
        raise ValueError(f"{key}: incomplete numeric URL rules")
    return (*key[:-1], counts["input"], size("input"), accepted, rejected, accepted - counts["updated"],
            accepted_bytes, size("head"), size("text"), counts["leading"] + counts["literal"], literals,
            numbers, size("number"), remaining, *(counts[k] for k in RULE_ROWS + RULE_ENDS + RULE_FIELDS))


def check_numeric_calls(groups):
    """Compare each trainer's byte counts with the operations recorded inside its callees."""
    expected, observed = Counter(), Counter()
    for key, counts in groups.items():
        phase = key[:3]
        if key[-1] == "rule":
            expected[phase, "equal"] += counts["leading"] + counts["literal"]
            expected[phase, "text"] += counts["leading_bytes"] + counts["literal_bytes"]
            expected[phase, "different"] += counts["different"]
            expected[phase, "fields"] += counts["number"]
            expected[phase, "digits"] += counts["number_bytes"]
            expected[phase, "missing"] += counts["missing"]
        elif key[-2:] == ("mpd_url_numeric_next", "prefix"):
            observed[phase, "equal"] += counts["equal"]
            observed[phase, "text"] += counts["equal_bytes"]
            observed[phase, "different"] += counts["block_diff"] + counts["tail_diff"]
        elif key[-2:] == ("mpd_url_numeric_next", "digits"):
            for kind in ("one", "short", "long", "full"):
                observed[phase, "fields"] += counts[kind]
                observed[phase, "digits"] += counts[kind + "_bytes"]
            observed[phase, "missing"] += counts["reject"]
    if expected != observed:
        mismatch = next(k for k in sorted(expected.keys() | observed.keys()) if expected[k] != observed[k])
        raise ValueError(f"{mismatch}: numeric URL counts disagree with the called functions")


def summarize(out):
    """Check independent byte and event identities for every owner and calling operation."""
    groups, transfers = defaultdict(Counter), defaultdict(Counter)
    compact, tokens, lines = defaultdict(Counter), defaultdict(Counter), defaultdict(Counter)
    durations, comparisons = defaultdict(Counter), defaultdict(Counter)
    readers = {"range": (HLS_RANGE_READER, HLS_RANGE_EVENTS), "decimal": (HLS_DECIMAL_READER, HLS_DECIMAL_EVENTS),
               "marker": (URL_MARKER_READER, URL_MARKER_EVENTS), "scheme": (URL_SCHEME_READER, URL_SCHEME_EVENTS),
               "geometry": (HLS_GEOMETRY_READER, HLS_GEOMETRY_EVENTS), "snapshot": ("read_snapshot", HLS_SNAPSHOT_EVENTS),
               "variable": (HLS_VARIABLE_READER, HLS_VARIABLE_EVENTS),
               "retain": (HLS_RETENTION_READER, HLS_RETENTION_EVENTS),
               "control": (XML_CONTROL_READERS[0], XML_CONTROL_EVENTS),
               "cleanup": (XML_CONTROL_READERS[1], XML_CLEANUP_EVENTS)}
    snapshot_searches = defaultdict(Counter)
    variable_searches = defaultdict(Counter)
    adjustments = defaultdict(Counter)
    by_reader = {kind: defaultdict(Counter) for kind in readers}
    flat_vectors = Counter()
    attributes, part_fields = defaultdict(Counter), defaultdict(Counter)
    live_rows, sizing = defaultdict(Counter), defaultdict(Counter)
    for r in iter_rows(out / "work.csv"):
        key = tuple(r[k] for k in ("fixture", "storage", "phase", "owner", "function", "caller"))
        kind, op = r["operation"].split(".", 1)
        if (kind not in ("xml", "utf8", "delimiter", "transfer", "size", "history", "media", "flat", "tag",
                         "reference", "cache", "prefix", "suffix", "value", "decode", "digits", "name",
                         "xmltext", "cdata", "qname", "joined", "attribute", "compact", "rule", "token", "split",
                         "encode", "assignment", "line", "duration", "equality", "segment", "part", "sizing",
                         "lexer", "fields", *readers)
                or int(r["count"]) <= 0 or int(r["bytes"]) < 0):
            raise ValueError(f"{key}: invalid work counter")
        if kind in ("lexer", "fields"):
            owner = reader_key(r, (HLS_LEXER,), include_path=True)
            if kind == "lexer":
                if op not in ("input", "accepted", "empty", "miss", "name", "value", "rest"):
                    raise ValueError(f"{key}: invalid HLS attribute event")
                group = attributes[owner]
                if op == "input" and r["owner"] == HLS_LEXER:
                    group["outlined"] += int(r["count"])
            else:
                if owner[4] != "read_part" or op not in ("input", "full", "partial", "fallback", "rest"):
                    raise ValueError(f"{key}: invalid HLS part fields")
                group = part_fields[owner]
            group[op] += int(r["count"])
            group[op + "_bytes"] += int(r["bytes"])
            continue
        if kind == "geometry":
            if int(r["bytes"]):
                raise ValueError(f"{key}: unexpected HLS geometry bytes")
            if op in ("skipped", "repeat"):
                if key[3:5] != ("measure_run", "measure_variable_duration"):
                    raise ValueError(f"{key}: invalid HLS geometry adjustment")
                adjustments[*key[:3], r["parent_id"], r["path"]][op] += int(r["count"])
                continue
        if kind in readers:
            reader, valid = readers[kind]
            if r["owner"] != reader or op not in valid:
                raise ValueError(f"{key}: invalid {kind} event")
            group = by_reader[kind][*key[:3], r["parent_id"], r["path"]]
            if kind in ("marker", "scheme", "geometry", "snapshot", "variable", "control", "cleanup", "retain"):
                if r["function"] != reader or group.setdefault("caller", r["caller"]) != r["caller"]:
                    raise ValueError(f"{key}: inconsistent {kind} caller")
            group[op] += int(r["count"])
            group[op + "_bytes"] += int(r["bytes"])
            continue
        if kind == "delimiter" and (key[5] == HLS_VARIABLE_READER or
                                    (key[5] == "read_snapshot" and r.get("outer_caller") in HLS_SNAPSHOT_ENTRIES)):
            searches = variable_searches if key[5] == HLS_VARIABLE_READER else snapshot_searches
            scan = searches[*key[:3], r["parent_id"], r["path"]]
            scan[op] += int(r["count"])
            scan[op + "_bytes"] += int(r["bytes"])
        if kind == "sizing":
            if r["path"].split(" > ")[-1] != "measure_run" or r["owner"] != "measure_run":
                raise ValueError(f"{key}: invalid HLS sizing owner")
            group = sizing[*key[:3], r["parent_id"], r["path"]]
            group[op] += int(r["count"])
            group[op + "_bytes"] += int(r["bytes"])
            continue
        if kind in ("segment", "part"):
            if op not in ("uri", *ROW_MODES, *ROW_FLAGS, "pending", "direct"):
                raise ValueError(f"{key}: invalid HLS row operation")
            group = live_rows[live_row_key(r), kind]
            group[op] += int(r["count"])
            group[op + "_bytes"] += int(r["bytes"])
            continue
        if kind == "equality":
            if op not in EQUALITY_EVENTS:
                raise ValueError(f"{key}: invalid equality observation")
            group = comparisons[equality_key(r)]
            group[op] += int(r["count"])
            group[op + "_bytes"] += int(r["bytes"])
            continue
        if kind == "duration" or (kind == "delimiter" and key[5] == "read_extinf_fraction"):
            if kind == "duration" and op not in ("number", "fields", "title", *HLS_DURATION_PATHS, *HLS_WIDTHS):
                raise ValueError(f"{key}: invalid HLS duration event")
            duration = durations[hls_duration_key(r)]
            event = "find_" + op if kind == "delimiter" else op
            duration[event] += int(r["count"])
            duration[event + "_bytes"] += int(r["bytes"])
            if kind == "duration":
                continue
        if kind == "line" or (kind == "delimiter" and key[5] == "mpd_hls_next_line_utf8"):
            if kind == "line" and op not in ("input", "empty", "cr", "plain", "stripped", "trim",
                                             "blank", "left", "right", "kept"):
                raise ValueError(f"{key}: invalid HLS line event")
            line = lines[hls_line_key(r)]
            # Only the physical stack includes a separate frame for an outlined line reader.
            if kind == "line" and op == "input" and r["path"].split(" > ")[-1] == HLS_TRIM_HELPER:
                line["helper_calls"] += int(r["count"])
            event = "find_" + op if kind == "delimiter" else op
            line[event] += int(r["count"])
            line[event + "_bytes"] += int(r["bytes"])
            if kind == "line":
                continue
        if kind == "compact":
            owners = [name for name in r["path"].split(" > ") if name in COMPACT_OWNERS]
            if len(owners) != 1 or int(r["bytes"]):
                raise ValueError(f"{key}: invalid compact HLS counter")
            compact[*key[:3], owners[0]][op] += int(r["count"])
            continue
        if kind == "flat":
            if r["function"] == "mpd_url_flat_relative_tail_scan" and op in ("long", "prefix"):
                flat_vectors[*key[:3], r["path"], op + "_bytes"] += int(r["bytes"])
                if op == "long":
                    flat_vectors[*key[:3], r["path"], op] += int(r["count"])
            # The same inline resolver serves first and subsequent references.
            resolver = ""
            if r["caller"] == "resolve_from_base_shared":
                resolver = reader_key(r, ("mpd_url_flat_relative_tail_scan",))[-1]
                if resolver not in URL_RESOLVERS:
                    raise ValueError(f"{key}: unknown shared URL resolver")
            group = groups[*key, resolver, kind]
        elif kind == "token":
            alphabet, op = op.split(".", 1)
            group = tokens[*key, alphabet]
        elif kind in ("transfer", "size"):
            if kind == "transfer" and op not in ("memcpy", "memmove", "memset"):
                raise ValueError(f"{key}: unknown memory operation")
            if kind == "size" and op not in TRANSFER_SIZES:
                raise ValueError(f"{key}: unknown transfer size")
            group = transfers[*key, r["module"], r["pc"], r["site"], r["call_site"], r["parent_id"], r["path"]]
        else:
            group = groups[*key, kind]
        group[op] += int(r["count"])
        group[op + "_bytes"] += int(r["bytes"])

    delimiters, validation, history, media, paths, tags, references = [], [], [], [], [], [], []
    caches, affixes, values, fields_read, names = [], [], [], [], []
    entities = []
    text_scans, qnames, runs, rules, xml_blocks, delimiter_blocks = [], [], [], [], [], []
    forwarded, decoded = Counter(), Counter()
    for key, counts in sorted(groups.items()):
        def size(op):
            return counts[op + "_bytes"]

        def check_names(fields):
            if counts.keys() - {name + suffix for name in fields.split() for suffix in ("", "_bytes")}:
                raise ValueError(f"{key}: unknown counter")

        if size("vector") != 16 * counts["vector"]:
            raise ValueError(f"{key}: invalid vector width")
        if key[-1] == "encode":
            check_names("prefix consumed remainder avx_input avx_tail avx32 strict16 strict4 prefix16 prefix4")
            continue
        if key[-1] == "split":
            continue  # Checked with the corresponding direct calls and transfers.
        if key[-1] == "assignment":
            check_names("input invalid before after no_equal no_quote one_single one_double long_single "
                        "long_double spaced_single spaced_double")
        elif key[-1] == "attribute":
            check_names("single double empty invalid truncated quote less end " + " ".join(ATTRIBUTE_LENGTHS))
        elif key[-1] in ("xmltext", "cdata"):
            check_names("input vector extra ahead scalar open close end")
            stops = counts["open"] + counts["close"]
            body = size("input") - size("open") - size("close") - size("end")
            probes = size("vector") + size("scalar")
            if (not counts["input"] or counts["input"] != stops + counts["end"] or body < 0
                    or size("open") < counts["open"] or size("close") < 3 * counts["close"]
                    or (key[-1] == "cdata" and (counts["open"] or size("end") > 2 * counts["end"]))
                    or (key[-1] == "xmltext" and size("end") != 0)
                    or size("extra") != 32 * counts["extra"] or counts["extra"] > counts["vector"]
                    or counts["ahead"] > min(stops, counts["vector"]) or size("ahead") > 15 * counts["ahead"]
                    or size("scalar") != counts["scalar"] or probes != body + stops + size("ahead")):
                raise ValueError(f"{key}: incomplete XML text scan")
            text_scans.append((*key, counts["input"], body, counts["open"], counts["close"], counts["end"],
                               counts["vector"], size("extra"), counts["scalar"], size("ahead")))
        elif key[-1] == "qname":
            check_names("input one plain colon local reject")
            probes = size("one") + size("plain") + size("colon")
            if (not counts["input"] or counts["input"] != counts["one"] + counts["plain"] + counts["colon"]
                    or counts["colon"] != counts["local"] + counts["reject"]
                    or size("input") != probes + size("local") + size("reject")
                    or size("one") != counts["one"] or size("plain") < 2 * counts["plain"]
                    or size("colon") < counts["colon"] + counts["local"] or size("local") < counts["local"]):
                raise ValueError(f"{key}: incomplete XML qualified name")
            qnames.append((*key[:-1], counts["input"], size("input"), counts["one"], counts["plain"],
                           counts["local"], counts["reject"], probes, size("local"), size("reject")))
        elif key[-1] == "name":
            check_names("input empty range ascii rejected unicode end stop")
            valid = counts["end"] + counts["stop"]
            units = counts["ascii"] + counts["unicode"]
            extras = counts["stop"] + counts["rejected"]
            if (not counts["input"] or counts["input"] != valid + counts["rejected"] + counts["empty"]
                    or size("input") or size("rejected") or size("empty") or units < valid
                    or size("ascii") != counts["ascii"] or size("range") != counts["range"]
                    or not 2 * counts["unicode"] <= size("unicode") <= 4 * counts["unicode"]
                    or size("stop") + size("end") != size("ascii") + size("unicode")
                    or not counts["unicode"] + extras <= counts["range"] <= units + extras):
                raise ValueError(f"{key}: incomplete XML name scan")
            names.append((*key[:-1], counts["input"], counts["empty"], counts["rejected"], counts["end"],
                          counts["stop"], counts["ascii"], counts["unicode"], size("unicode"), counts["range"]))
        elif key[-1] == "rule":
            check_names("input leading literal number head text " + " ".join(RULE_ENDS + RULE_FIELDS + RULE_ROWS))
            rules.append(numeric_rule_row(key, counts))
        elif key[-1] == "digits":
            check_names("input reject one short long full unused checked")
            widths = ("one", "short", "long", "full")
            matched = sum(counts[k] for k in widths)
            digits = sum(size(k) for k in widths)
            if (not counts["input"] or counts["input"] != matched + counts["reject"]
                    or counts["checked"] != matched or counts["unused"] != matched
                    or size("input") != digits + size("unused") + size("reject")
                    or size("reject") > 20 * counts["reject"] or digits + size("unused") > 20 * matched
                    or size("one") != counts["one"] or size("full") != 20 * counts["full"]
                    or not 2 * counts["short"] <= size("short") <= 9 * counts["short"]
                    or not 10 * counts["long"] <= size("long") <= 19 * counts["long"]
                    or not counts["full"] <= size("checked") <= digits):
                raise ValueError(f"{key}: incomplete numeric URL fields")
            fields_read.append((*key[:-1], counts["input"], size("input"), counts["reject"], size("reject"),
                                matched, digits, size("unused"), *(counts[k] for k in widths), size("checked")))
        elif key[-1] in ("value", "decode"):
            check_names("input vector ascii prefix plain entity other invalid full done "
                        "before between after literal amp angle quote decimal hex")
            values.append(value_row(key, counts))
            entities.append(entity_spans(key, counts))
        elif key[-1] in ("prefix", "suffix"):
            check_names("empty short long vector block_diff ahead unused tail equal tail_diff")
            affixes.append(affix_row(key, counts))
        elif key[-1] == "cache":
            check_names("lookup hit miss length pointer short long equal prefix first middle last")
            caches.append(cache_row(key[:-1], counts))
        elif key[-1] == "reference":
            fields = "text attribute short medium long hit miss checked"
            check_names(fields)
            calls = counts["text"] + counts["attribute"]
            length = size("text") + size("attribute")
            if (not calls or calls != counts["hit"] + counts["miss"]
                    or calls != counts["short"] + counts["medium"] + counts["long"]
                    or length != size("hit") + size("miss") or size("hit") < counts["hit"]
                    or counts["checked"] != counts["hit"] or not counts["hit"] <= size("checked") <= size("hit")
                    or length != size("short") + size("medium") + size("long")
                    or size("short") > 15 * counts["short"] or size("long") < 64 * counts["long"]
                    or not 16 * counts["medium"] <= size("medium") <= 63 * counts["medium"]):
                raise ValueError(f"{key}: incomplete XML reference scan")
            references.append((*key[:-1], calls, length, *(v for name in fields.split()
                                                          for v in (counts[name], size(name)))))
        elif key[-1] == "tag":
            check_names("input extinf byterange named other")
            outcomes = ("extinf", "byterange", "named", "other")
            if (not counts["input"] or counts["input"] != sum(counts[name] for name in outcomes)
                    or size("input") != sum(size(name) for name in outcomes)
                    or any(size(name) < 8 * counts[name] for name in outcomes[:-1])
                    or size("other") < counts["other"]):
                raise ValueError(f"{key}: incomplete HLS tag dispatch")
            tags.append((*key[:-1], counts["input"], size("input"),
                         *(v for name in outcomes for v in (counts[name], size(name)))))
        elif key[-1] == "flat":
            check_names("short medium long prefix scalar unused end query fragment slash colon escape borrow reject")
            lengths = ("short", "medium", "long")
            stops = ("end", "query", "fragment", "slash", "colon", "escape")
            calls = sum(counts[name] for name in lengths)
            available = sum(size(name) for name in lengths)
            consumed = sum(size(name) for name in stops)
            if (not calls or any(counts[k] != calls for k in ("prefix", "scalar", "unused"))
                    or size("short") > 15 * counts["short"] or size("long") < 64 * counts["long"]
                    or not 16 * counts["medium"] <= size("medium") <= 63 * counts["medium"]
                    or calls != sum(counts[name] for name in stops)
                    or any(size(name) < counts[name] for name in stops[1:])
                    or counts["reject"] < counts["slash"] + counts["colon"] + counts["escape"]
                    or calls != counts["borrow"] + counts["reject"]
                    or size("borrow") < counts["borrow"] or available != size("borrow") + size("reject")
                    or consumed != size("prefix") + size("scalar") or available != consumed + size("unused")):
                raise ValueError(f"{key}: incomplete URL path scan")
            paths.append((*key[:6], calls, available, consumed, size("prefix"), size("scalar"), size("unused"),
                          *(counts[n] for n in (*lengths, *stops, "borrow", "reject")), key[-2]))
        elif key[-1] == "media":
            check_names("input ascii64 lookahead tail")
            if (not counts["input"] or counts["tail"] != counts["input"] or counts["lookahead"] > counts["input"]
                    or size("lookahead") != 64 * counts["lookahead"] or size("ascii64") != 64 * counts["ascii64"]
                    or size("lookahead") > size("tail") or size("input") != size("ascii64") + size("tail")):
                raise ValueError(f"{key}: incomplete media validation")
            forwarded[*key[:3], "calls"] += counts["tail"]
            forwarded[*key[:3], "bytes"] += size("tail")
            media.append((*key[:-1], counts["input"], size("input"), counts["ascii64"], size("ascii64"),
                          size("lookahead"), size("tail")))
        elif key[-1] == "history":
            check_names("request sequential backward forward full")
            directions = ("sequential", "backward", "forward")
            actual = sum(size(name) for name in directions)
            if (counts["request"] != sum(counts[name] for name in directions) or actual > size("request")
                    or counts["full"] > size("full") or counts["request"] > size("request")):
                raise ValueError(f"{key}: incomplete history reads")
            history.append((*key[:-1], counts["request"], size("request"), actual, counts["sequential"],
                            counts["backward"], counts["forward"], counts["full"], size("full")))
        elif key[-1] == "joined":
            check_names("directory tail " + " ".join(JOIN_REASONS + JOIN_SHAPES))
        elif key[-1] == "delimiter":
            check_names("search vector scalar first second miss ahead overlap final_miss depth1 depth2 depth3 depth4 longer")
            search, blocks = delimiter_metrics(key, counts)
            delimiters.append((*key[:-1], *search))
            delimiter_blocks.append((*key[:-1], *blocks))
        else:
            xml_paths = ("clean", "whitespace", "leading", "other", "filter") if key[-1] == "xml" else ()
            check_names("input vector ascii ascii64 lookahead prefix tail scalar rejected two three four "
                        "first same change single gap group2 group3 group4 " + " ".join(xml_paths))
            if key[-1] == "utf8" and key[3] == "media_utf8_valid":
                decoded[*key[:3], "calls"] += counts["input"]
                decoded[*key[:3], "bytes"] += size("input")
            if (not counts["input"] or counts["rejected"] > counts["input"]
                    or counts["vector"] != counts["ascii"] + counts["prefix"]
                    or size("ascii64") != 64 * counts["ascii64"] or size("lookahead") != 64 * counts["lookahead"]
                    or counts["lookahead"] > counts["ascii"]
                    or size("ascii") != counts["ascii"] * 16 or size("prefix") > 15 * counts["prefix"]
                    or size("tail") != counts["tail"] or not 2 * counts["scalar"] <= size("scalar") <= 4 * counts["scalar"]
                    or size("input") != sum(size(k) for k in ("ascii", "ascii64", "prefix", "tail", "scalar", "rejected"))):
                raise ValueError(f"{key}: incomplete UTF-8 validation")
            loaded = size("vector") + size("ascii64") + size("lookahead")
            if xml_paths:
                clean, whitespace, leading, other, filters = (counts[k] for k in xml_paths)
                if (any(size(k) != 16 * counts[k] for k in xml_paths)
                        or clean + whitespace != counts["ascii"] or leading + other != counts["prefix"]
                        or filters != whitespace + leading + other
                        or leading > counts["scalar"] + counts["rejected"]
                        or other > size("prefix") + counts["rejected"]):
                    raise ValueError(f"{key}: incomplete XML vector blocks")
                if counts["vector"]:
                    xml_blocks.append((*key[:-1], counts["vector"], clean, whitespace, leading, other, filters))
            row = utf8_runs(key, counts)
            if counts["scalar"]:
                runs.append(row)
            validation.append((*key, counts["input"], size("input"), loaded // 16, loaded,
                               size("ascii") + size("ascii64"), counts["prefix"], size("prefix"),
                               size("tail"), counts["scalar"], size("scalar"), counts["rejected"], size("rejected"),
                               counts["ascii64"], size("lookahead")))
    check_numeric_calls(groups)
    fields = "fixture storage phase owner function caller "
    if forwarded != decoded:
        raise ValueError("Media validation tails disagree with UTF-8 decoder inputs")
    save(out / "xml-text.csv", fields + "kind calls body_bytes open close at_end vector_blocks extra_bytes "
         "scalar_probes ahead_bytes", text_scans)
    save(out / "xml-names.csv", fields + "calls empty rejected at_end stopped ascii unicode unicode_bytes ranges", names)
    save(out / "xml-qnames.csv", fields + "calls input_bytes one plain prefixed rejected first_scan_bytes "
         "local_bytes rejected_tail_bytes", qnames)
    save(out / "numeric-fields.csv", fields + "calls window_bytes rejected rejected_window_bytes matched digits "
         "unused one short long full checked_digits", fields_read)
    save(out / "numeric-rules.csv", fields + "rows input_bytes accepted rejected steady accepted_bytes head_bytes "
         "text_bytes literals literal_bytes fields digits remaining_bytes " + " ".join(RULE_ROWS + RULE_ENDS + RULE_FIELDS),
         rules)
    save(out / "xml-values.csv", fields + "kind calls input_bytes vector_loads ascii_bytes prefixes prefix_bytes "
         "scalars plain entities entity_bytes other other_bytes invalid invalid_bytes full full_bytes "
         "completed output_bytes", values)
    save(out / "xml-entity-spans.csv", fields + "kind calls consumed_bytes with_entities before_bytes gaps "
         "between_bytes after_bytes literal_values literal_bytes entities entity_bytes amp amp_bytes "
         "angle angle_bytes quote quote_bytes decimal decimal_bytes hex hex_bytes", entities)
    save(out / "affixes.csv", fields + "direction calls limit_bytes empty short long equal block_diff tail_diff "
         "matched_bytes vector_pairs scalar_bytes loaded_bytes lookahead_bytes unused_bytes", affixes)
    save(out / "url-cache.csv", fields + "lookups hits misses available_slots probes length_skips pointer_hits "
         "comparisons input_bytes short long equal equal_bytes different common_prefix_bytes first middle last", caches)
    save(out / "xml-references.csv", fields + "calls input_bytes text text_bytes attribute attribute_bytes "
         "short short_bytes medium medium_bytes long long_bytes hit hit_bytes miss miss_bytes checked checked_bytes",
         references)
    save(out / "hls-tags.csv", fields + "calls input_bytes extinf extinf_bytes byterange byterange_bytes "
         "named named_bytes other other_bytes", tags)
    save(out / "url-paths.csv", fields + "calls input_bytes consumed_bytes vector_prefix_bytes scalar_bytes "
         "remaining_bytes short medium long end query fragment slash colon escape borrow reject resolver", paths)
    save(out / "media-validation.csv", fields + "calls input_bytes blocks64 ascii_bytes lookahead_bytes tail_bytes",
         media)
    save(out / "history-reads.csv", fields + "requests requested_bytes read_bytes sequential backward forward "
         "full_reads full_bytes", history)
    save(out / "delimiter-search.csv", fields + "searches first second miss available_bytes consumed_bytes "
         "vector_loads scalar_bytes loaded_bytes lookahead_bytes overlap_bytes", delimiters)
    save(out / "delimiter-blocks.csv", fields + " ".join(DELIMITER_BLOCKS), delimiter_blocks)
    save(out / "xml-vector-blocks.csv", fields + "vector_loads clean_blocks only_whitespace leading_high "
         "other_exceptions filters", xml_blocks)
    save(out / "utf8-validation.csv", fields + "kind calls input_bytes vector_loads vector_bytes ascii_bytes "
         "prefixes prefix_bytes tail_bytes scalars scalar_bytes rejected remaining_bytes blocks64 lookahead_bytes", validation)
    save(out / "utf8-runs.csv", fields + "kind scalars scalar_bytes two three four first same change single gap "
         "preceding_ascii_bytes runs groups2 groups3 groups4 grouped_scalars grouped_bytes", runs)
    entries = work_calls(out)
    return dict(searches=sum(r[6] for r in delimiters), validations=sum(r[7] for r in validation),
                utf8_runs=sum(r[-6] for r in runs), utf8_grouped_scalars=sum(r[-2] for r in runs),
                utf8_grouped_bytes=sum(r[-1] for r in runs),
                **transfer_sizes(out, transfers),
                **joined_urls(out, groups, transfers),
                **compact_metadata(out, compact, entries["compact"]),
                **hls_run_sizing(out, sizing, entries["sizing"], compact),
                **hls_geometry(out, by_reader["geometry"], adjustments, entries, compact),
                **hls_retention(out, by_reader["retain"], entries[HLS_RETENTION_READER], entries["retention_tags"]),
                **packed_tokens(out, tokens, groups, transfers, entries),
                **xml_attributes(out, groups),
                **xml_assignments(out, groups),
                **hls_lines(out, lines, entries),
                **hls_ranges(out, by_reader["range"], entries[HLS_RANGE_READER]),
                **hls_decimals(out, by_reader["decimal"], entries[HLS_DECIMAL_READER]),
                **url_markers(out, by_reader["marker"], entries[URL_MARKER_READER], flat_vectors),
                **url_schemes(out, by_reader["scheme"], entries[URL_SCHEME_READER]),
                **hls_attributes(out, attributes, part_fields, entries),
                **hls_snapshot_tags(out, by_reader["snapshot"], entries["read_snapshot"],
                                    entries["snapshot_children"], snapshot_searches),
                **hls_variable_lines(out, by_reader["variable"], entries[HLS_VARIABLE_READER],
                                     entries["variable_sinks"], variable_searches),
                **xml_control_scans(out, by_reader["control"], by_reader["cleanup"], entries),
                **hls_durations(out, durations, entries["read_extinf_fraction"]),
                **byte_equality(out, comparisons, entries["mpd_bytes_equal_long"]),
                **hls_live_rows(out, live_rows, entries["hls_compact_append"]),
                affix_scans=sum(r[7] for r in affixes), affix_scalar_bytes=sum(r[-4] for r in affixes),
                cache_lookups=sum(r[6] for r in caches), cache_hits=sum(r[7] for r in caches),
                cache_comparisons=sum(r[13] for r in caches),
                xml_references=sum(r[6] for r in references), xml_reference_hits=sum(r[-6] for r in references),
                xml_reference_bytes=sum(r[-1] for r in references),
                xml_value_calls=sum(r[7] for r in values), xml_value_scalars=sum(r[13] for r in values),
                xml_value_plain=sum(r[14] for r in values),
                xml_entity_values=sum(r[9] for r in entities), xml_before_entity_bytes=sum(r[10] for r in entities),
                text_scans=sum(r[7] for r in text_scans), text_body_bytes=sum(r[8] for r in text_scans),
                text_scalar_probes=sum(r[14] for r in text_scans),
                xml_name_reads=sum(r[6] for r in names), xml_name_ranges=sum(r[-1] for r in names),
                xml_qnames=sum(r[6] for r in qnames), xml_qname_single=sum(r[8] for r in qnames),
                xml_qname_probes=sum(r[12] for r in qnames),
                numeric_fields=sum(r[10] for r in fields_read), numeric_digits=sum(r[11] for r in fields_read),
                numeric_checked_digits=sum(r[-1] for r in fields_read),
                numeric_rows=sum(r[6] for r in rules), numeric_steady=sum(r[10] for r in rules),
                numeric_rejected=sum(r[9] for r in rules),
                hls_tags=sum(r[6] for r in tags), hls_extinf=sum(r[8] for r in tags),
                url_scans=sum(r[6] for r in paths), url_scalar_bytes=sum(r[10] for r in paths),
                history_bytes=sum(r[8] + r[13] for r in history), media_ascii_bytes=sum(r[9] for r in media),
                xml_vector_bytes=sum(r[10] for r in validation if r[6] == "xml"))
