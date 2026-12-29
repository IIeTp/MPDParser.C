"""Relate native comparison results to the object files and code addresses in a profile."""
import argparse
from bisect import bisect_right
from collections import Counter, defaultdict
import json
from pathlib import Path
import subprocess

from native_corpus import digest, read, save
from native_lines import functions, text_section


def verify_text(code, linked, relocations):
    """Only the linker's displacement slots and a known GOT load relaxation may differ."""
    data = bytearray(linked)
    if len(code) != len(data):
        raise ValueError("Incomplete object text")
    for offset, kind in relocations:
        if kind not in ("R_X86_64_PC32", "R_X86_64_PLT32", "R_X86_64_REX_GOTPCRELX"):
            raise ValueError(f"Unknown text relocation {kind}")
        if not 0 <= offset <= len(data) - 4:
            raise ValueError("Invalid text relocation")
        if kind == "R_X86_64_REX_GOTPCRELX" and offset >= 3:
            # The linker can turn a RIP-relative MOV through the GOT into a direct LEA.
            if (0x40 <= code[offset - 3] <= 0x4f and code[offset - 1] & 0xc7 == 5
                    and code[offset - 2] == 0x8b and data[offset - 2] == 0x8d):
                data[offset - 2] = 0x8b
        data[offset:offset + 4] = code[offset:offset + 4]
    if data != code:
        raise ValueError("Object text differs from the linked library")


def placement(symbols, locations):
    # Local names may occur in multiple translation units. Match the entire set of offsets.
    bases = None
    for offset, name, size in symbols:
        options = {pc - offset for pc in locations[name, size]}
        bases = options if bases is None else bases & options
    if not bases or len(bases) != 1:
        raise ValueError("Ambiguous or missing object in linked library")
    return bases.pop()


def function_template(code, slots, offset, size):
    """Keep the original instruction bytes and the relative positions and kinds of linker slots."""
    end = offset + size
    if offset < 0 or size <= 0 or end > len(code):
        raise ValueError("Invalid function extent")
    local = []
    for pc, kind in slots:
        if pc >= end or pc + 4 <= offset:
            continue
        if pc < offset or pc + 4 > end:
            raise ValueError("Relocation crosses a function boundary")
        local.append((pc - offset, kind))
    local.sort()
    if any(b[0] < a[0] + 4 for a, b in zip(local, local[1:])):
        raise ValueError("Overlapping relocations")
    return code[offset:end], tuple(local)


def inventory(library, *, counted=False, templates=None):
    directory = library.parent / "CMakeFiles/mpdparser_c_objects.dir"
    objects = sorted(directory.rglob("*.c.o"))
    if not objects:
        raise ValueError(f"No CMake object files under {directory}")
    if counted:
        objects.append(library.parent / "transfers.o")
    linked = functions(library)
    start, body = text_section(library)
    locations = defaultdict(list)
    for pc, (name, code) in linked.items():
        locations[name, len(code)].append(pc)
    details = json.loads(subprocess.check_output(
        ["llvm-readelf-22", "--elf-output-style=JSON", "-SW", "-s", "-r", *objects]))
    entries, hashes, used = {}, {}, set()
    for path, obj in zip(objects, details, strict=True):
        unit = path.name if path.parent == library.parent else str(path.relative_to(directory))
        if Path(obj["FileSummary"]["File"]) != path or obj["FileSummary"]["Arch"] != "x86_64":
            raise ValueError(f"{unit}: unexpected ELF object")
        hashes[unit] = digest(path)
        sections = {e["Section"]["Index"]: e["Section"] for e in obj["Sections"]}
        text, = [s for s in sections.values() if s["Name"]["Name"] == ".text"]
        if not text["Size"]:
            continue
        symbols = [(s["Value"], s["Name"]["Name"], s["Size"]) for row in obj["Symbols"]
                   if (s := row["Symbol"])["Section"]["Value"] == text["Index"]
                   and s["Type"]["Name"] == "Function" and s["Size"]]
        base = placement(symbols, locations)
        pos = base - start
        if pos < 0:
            raise ValueError(f"{unit}: invalid text offset")
        slots = [(r["Relocation"]["Offset"], r["Relocation"]["Type"]["Name"])
                 for sec in obj["Relocations"] if sections[sec["SectionIndex"]]["Info"] == text["Index"]
                 for r in sec["Relocs"]]
        code = path.read_bytes()[text["Offset"]:text["Offset"] + text["Size"]]
        verify_text(code, body[pos:pos + text["Size"]], slots)
        for offset, name, size in symbols:
            pc = base + offset
            if pc in used or (unit, name) in entries:
                raise ValueError(f"{unit}: duplicate function {name}")
            entries[unit, name] = (pc, linked[pc][1])
            if templates is not None:
                templates[unit, name] = function_template(code, slots, offset, size)
            used.add(pc)
    if used != linked.keys():
        raise ValueError("Some library functions have no corresponding object file")
    return entries, hashes


def classify(a, b, same_object):
    if not a or not b:
        return "added" if b else "removed"
    if not same_object:
        return "different_object"
    if a[0] != b[0]:
        return "moved"
    return "identical" if a[1] == b[1] else "relinked"


CODE_KINDS = ("same", "moved", "relocated", "moved_relocated", "changed", "added", "removed", "other")


def code_change(a, b, original, candidate):
    """Describe byte equality separately from changes elsewhere in a translation unit."""
    if (a is None) != (original is None) or (b is None) != (candidate is None) or not (a or b):
        raise ValueError("Inconsistent function templates")
    if not a or not b:
        return "added" if b else "removed"
    moved = a[0] != b[0]
    if a[1] == b[1]:
        return "moved" if moved else "same"
    if original == candidate:
        return "moved_relocated" if moved else "relocated"
    return "changed"


def function_lookup(entries):
    """Resolve local symbols by address, even when names repeat in different object files."""
    by_address = {pc: (k, len(body)) for k, (pc, body) in entries.items()}
    starts = sorted(by_address)

    def lookup(pc, owner):
        index = bisect_right(starts, pc) - 1
        if index < 0:
            raise ValueError(f"{pc:#x} precedes the first function")
        start = starts[index]
        (unit, name), size = by_address[start]
        if pc >= start + size or name != owner:
            raise ValueError(f"{pc:#x} is outside its owning function {owner}")
        return unit
    return lookup


CALLER_FIELDS = "caller_object caller caller_function caller_site call_pc return_pc compatible_path".split()


def caller_index(profile, boundary, expected):
    if expected is None:
        return None
    samples, index = Counter(), {}
    for call in read(profile / "parser-callers.csv"):
        record = call["record"]
        if record in index:
            raise ValueError(f"{record}: duplicate parser caller")
        samples[call["status"]] += int(call["samples"])
        index[record] = call
    if dict(samples) != expected:
        raise ValueError("Parser caller sample totals differ from profile")
    return {i: row for i, row in index.items() if row["boundary"] == boundary}


def caller_context(row, key, call, reference, changes):
    """Check the direct edge in the sampled binary only. A compatible source path is separate evidence."""
    record, status = row["record"], call["status"]
    if (any(call[k] != row[k] for k in ("record", "fixture", "storage", "boundary", "phase",
                                       "owner", "samples", "estimated_ns"))
            or int(call["address"], 16) != int(row["owner_pc"], 16)):
        raise ValueError(f"{record}: parser caller differs from sampled owner")
    ret = int(call["return_pc"], 16)
    code = ""
    if status == "direct":
        caller = call["caller_object"], call["caller"]
        if caller not in reference:
            raise ValueError(f"{record}: unknown caller")
        base, body = reference[caller]
        pc = int(call["call_pc"], 16)
        # x86-64 CALL rel32 stores the displacement relative to the next instruction.
        offset = pc - base
        if (ret != pc + 5 or not 0 <= offset <= len(body) - 5 or body[offset] != 0xe8
                or ret + int.from_bytes(body[offset + 1:offset + 5], "little", signed=True) != reference[key][0]):
            raise ValueError(f"{record}: call does not reach the sampled function")
        code = changes[caller]
    elif (status not in ("no_rule", "no_return", "unverified") or bool(ret) != (status == "unverified")
          or any(call[k] for k in CALLER_FIELDS if k != "return_pc")):
        raise ValueError(f"{record}: inconsistent unresolved caller")
    return status, code, *(call[k] for k in CALLER_FIELDS)


def observations(out, profile, module, reference, categories, boundary, changes, caller_samples=None):
    lookup = function_lookup(reference)
    callers = caller_index(profile, boundary, caller_samples)
    contexts, edges = defaultdict(Counter), []
    totals, code = defaultdict(Counter), defaultdict(Counter)
    records = []
    for row in read(profile / "owners.csv"):
        if row["boundary"] != boundary:
            continue
        key = row["fixture"], row["storage"], row["workload"]
        unit, category, change = "", "other", "other"
        if row["owner_module"] == module and row["evidence"] in ("instruction", "transfer_call"):
            unit = lookup(int(row["owner_pc"], 16), row["owner"])
            category = categories[unit, row["owner"]]
            change = changes[unit, row["owner"]]
        status, caller_code, fields = "other", "", [""] * len(CALLER_FIELDS)
        if unit and row["evidence"] == "instruction":
            status = "not_profiled"
            if callers is not None:
                call = callers.pop(row["record"], None)
                if call is None:
                    raise ValueError(f"{row['record']}: missing parser caller")
                status, caller_code, *fields = caller_context(row, (unit, row["owner"]), call, reference, changes)
        contexts[key][change, status, caller_code] += int(row["samples"])
        edges.append((row["record"], *key, boundary, row["phase"], row["evidence"], unit, row["owner"],
                      row["owner_pc"], row["path"], row["context_site"], change, status, caller_code, *fields,
                      row["samples"], row["estimated_ns"]))
        totals[key][category] += int(row["samples"])
        code[key][change] += int(row["samples"])
        records.append((row["record"], *key, row["phase"], unit, row["owner"], row["path"], row["context_site"],
                        category, row["samples"], row["estimated_ns"], change))
    expected = {(r["fixture"], r["storage"], r["workload"]): int(r["samples"])
                for r in read(profile / "timing.csv") if r["boundary"] == boundary}
    if callers:
        raise ValueError("Parser caller without a sampled instruction")
    if not expected or any({k: v.total() for k, v in ledger.items()} != expected for ledger in (totals, code, contexts)):
        raise ValueError("Layout sample totals differ from profile")
    save(out / "layout-callers.csv", "record fixture storage workload boundary phase evidence object owner owner_pc "
         "path site code caller_status caller_code " + " ".join(CALLER_FIELDS) + " samples estimated_ns", edges)
    save(out / "layout-owners.csv", "record fixture storage workload phase object owner path site category samples "
         "estimated_ns code", records)
    return totals, code, contexts


def by_fixture(profile, comparison, report, totals, code, contexts, out):
    rows, functions, pairs = [], [], []
    columns = "identical relinked moved different_object added removed other".split()
    for storage, verdict in report["modes"].items():
        folder = comparison / storage
        mode = json.loads((folder / "result.json").read_text())
        if (mode["status"] != verdict or mode["sha256"] != report["sha256"] or mode["storage"] != storage
                or mode["boundary"] != report["boundary"]
                or digest(folder / "manifest-coverage.csv") != digest(profile / "manifest-coverage.csv")):
            raise ValueError("Profile and comparison use different inputs")
        workloads = {r["fixture"]: r["workload"] for r in read(profile / (storage + "-memory.csv"))}
        measured = read(folder / "memory.csv")
        if len(measured) != len(workloads) or {r["fixture"]: r["workload"] for r in measured} != workloads:
            raise ValueError("Compiler layout comparison requires matching workloads")
        timings = read(folder / "comparison.csv")
        if len(timings) != len(workloads) or {r["fixture"] for r in timings} != workloads.keys():
            raise ValueError("Missing or repeated timing result")
        for r in timings:
            name = r["fixture"]
            workload = workloads[name]
            source = storage if (name, storage, workload) in totals else "ordinary"
            key = name, source, workload
            counts = totals.get(key)
            if not counts or sum(counts[c] for c in columns) != counts.total():
                raise ValueError(f"{name}: no profile for {workload}")
            if r["status"] != report["problems"][storage].get(name, "pass"):
                raise ValueError(f"{name}: inconsistent timing decision")
            if key not in code or sum(code[key][c] for c in CODE_KINDS) != counts.total():
                raise ValueError(f"{name}: inconsistent function sample counts")
            fields = (name, storage, source, workload, r["status"], r["change_pct"], r["cpu_change_pct"], counts.total())
            rows.append((*fields, *(counts[c] for c in columns)))
            functions.append((*fields, *(code[key][c] for c in CODE_KINDS)))
            for pair, n in sorted(contexts[key].items()):
                pairs.append((*fields[:-1], *pair, n))
    header = "fixture storage profile_storage workload status change_pct cpu_change_pct "
    save(out / "layout.csv", header + "samples " + " ".join(columns), rows)
    save(out / "layout-code.csv", header + "samples " + " ".join(CODE_KINDS), functions)
    save(out / "layout-context.csv", header + "code caller_status caller_code samples", pairs)


def analyze(baseline, candidate, profile, comparison, out):
    info = json.loads((profile / "result.json").read_text())
    report = json.loads((comparison / "result.json").read_text())
    if (info["status"] != "pass" or report["storage"] != "both" or report["memory_only"]
            or set(report["modes"]) != {"ordinary", "packed"} or info["coverage"] != report["coverage"]
            or info["urls"] != report["urls"] or info["sha256"]["fixtures"] != report["sha256"]["fixtures"]):
        raise ValueError("Expected complete, matching profile and timing reports")
    hashes = {"baseline": digest(baseline), "candidate": digest(candidate)}
    if (any(report["sha256"][k] != v for k, v in hashes.items())
            or info["sha256"]["library"] not in hashes.values()):
        raise ValueError("Profile or comparison belongs to different libraries")
    side = "candidate" if info["sha256"]["library"] == hashes["candidate"] else "baseline"
    module, = [name for name in info["attribution"]["symbols"] if Path(name).name == "profile.so"]
    original, trial = {}, {}
    a, left = inventory(baseline, templates=original)
    b, right = inventory(candidate, templates=trial)
    records, categories, changes = [], {}, {}
    for key in sorted(a.keys() | b.keys()):
        unit, name = key
        x, y = a.get(key), b.get(key)
        category = categories[key] = classify(x, y, left.get(unit) == right.get(unit))
        change = changes[key] = code_change(x, y, original.get(key), trial.get(key))
        records.append((unit, name, category, hex(x[0]) if x else "", hex(y[0]) if y else "",
                        len(x[1]) if x else "", len(y[1]) if y else "", int(x[1] == y[1]) if x and y else "",
                        int(original[key] == trial[key]) if x and y else "", change))
    out.mkdir(parents=True)
    save(out / "objects.csv", "object baseline_sha256 candidate_sha256",
         ((k, left.get(k, ""), right.get(k, "")) for k in sorted(left.keys() | right.keys())))
    save(out / "layout-functions.csv", "object owner category baseline_pc candidate_pc baseline_size candidate_size "
         "same_linked_bytes same_template code", records)
    attribution = info["attribution"]
    caller_samples = attribution["parser_callers"]["samples"] if "parser_callers" in attribution else None
    totals, code, contexts = observations(out, profile, module, b if side == "candidate" else a,
                                         categories, report["boundary"], changes, caller_samples)
    by_fixture(profile, comparison, report, totals, code, contexts, out)
    statuses, callers = Counter(), Counter()
    for (_, status, change), n in sum(contexts.values(), Counter()).items():
        statuses[status] += n
        if status == "direct":
            callers[change] += n
    result = dict(profile_side=side, boundary=report["boundary"], sha256=hashes, coverage=report["coverage"],
                  functions=Counter(categories.values()), samples=sum(totals.values(), Counter()),
                  code_functions=Counter(changes.values()), code_samples=sum(code.values(), Counter()),
                  caller_samples=statuses, caller_code_samples=callers)
    (out / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("baseline", "candidate", "profile", "comparison", "output"):
        parser.add_argument(key, type=Path)
    args = parser.parse_args()
    print(analyze(args.baseline, args.candidate, args.profile, args.comparison, args.output))
