"""Resolve sampled PCs with a byte-checked line table and preserve every inline frame."""
from bisect import bisect_right
from collections import Counter, defaultdict
import json
import os
from pathlib import Path
import re
import subprocess

from native_corpus import DRIVER_CALLS, digest, read, save

ROOT = Path(__file__).resolve().parents[1]
TRANSFERS = {"memcpy", "memmove", "memset"}


def text_section(path):
    listing = subprocess.check_output(["llvm-readelf-22", "-SW", path], text=True)
    data = re.search(r"\.text\s+PROGBITS\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)", listing)
    if not data:
        raise ValueError(f"{path}: missing executable text")
    address, offset, size = (int(value, 16) for value in data.groups())
    with path.open("rb") as f:
        f.seek(offset)
        code = f.read(size)
    if len(code) != size:
        raise ValueError(f"{path}: truncated executable text")
    return address, code


def functions(path):
    names = subprocess.check_output(["llvm-nm-22", "-n", "-S", "--defined-only", path], text=True)
    address, code = text_section(path)
    result = {}
    for line in names.splitlines():
        fields = line.split(maxsplit=3)
        if len(fields) != 4 or fields[2] not in ("t", "T"):
            continue
        start, size = (int(x, 16) for x in fields[:2])
        i = start - address
        if size and 0 <= i <= len(code) - size:
            result[start] = fields[3], code[i:i + size]
    if not result:
        raise ValueError(f"No function symbols in {path}")
    return result


def sampled_instructions(module, requested):
    """Decode only exact instruction starts inside the sampled function's machine code."""
    symbols = functions(module)
    starts = sorted(symbols)
    listing = subprocess.check_output(["llvm-objdump-22", "-d", "-j", ".text", module], text=True)
    result = {}
    # LLVM prints individual x86 bytes and one 32-bit word per AArch64 instruction.
    arm = "file format elf64-littleaarch64" in listing
    pattern = r"^\s*([0-9a-f]+): +([0-9a-f ]+)\t(.+)$"
    for address, raw, text in re.findall(pattern, listing, re.M):
        pc = int(address, 16)
        if pc not in requested:
            continue
        index = bisect_right(starts, pc) - 1
        if index < 0 or pc in result:
            raise ValueError(f"{module}: missing or ambiguous instruction owner at {pc:#x}")
        start = starts[index]
        name, code = symbols[start]
        offset = pc - start
        data = bytes.fromhex(raw)
        if arm:
            data = data[::-1]
        assembly = " ".join(text.split())
        if (name != requested[pc] or not data or data != code[offset:offset + len(data)] or
                not assembly or "<unknown>" in assembly or (arm and len(data) != 4)):
            raise ValueError(f"{module}: invalid instruction for {requested[pc]} at {pc:#x}")
        result[pc] = hex(offset), data.hex(" "), assembly
    if missing := requested.keys() - result.keys():
        raise ValueError(f"{module}: no instruction begins at {min(missing):#x}")
    return result


def instruction_report(out, runner, library, expected):
    """Report observed PCs separately from calls inferred from a stack or active operation."""
    modules = {str(runner): runner, str(library): library}
    requested = defaultdict(dict)
    totals = defaultdict(Counter)
    events = read(out / "addresses.csv")
    owners = read(out / "owners.csv")
    for i, (event, row) in enumerate(zip(events, owners, strict=True), 1):
        if int(row["record"]) != i:
            raise ValueError("Instruction records out of order")
        if row["evidence"] != "instruction":
            continue
        module, pc, name = row["owner_module"], int(row["owner_pc"], 16), row["owner"]
        if (module not in modules or event["module"] != module or int(event["address"], 16) != pc or
                any(event[k] != row[k] for k in ("fixture", "storage", "boundary", "phase", "samples")) or
                requested[module].setdefault(pc, name) != name):
            raise ValueError("Instruction differs from sampled address or owner")
        key = (row["storage"], row["boundary"], module, pc, name, row["path"],
               row["context_function"], row["context_site"])
        totals[key]["n"] += int(row["samples"])
        totals[key]["ns"] += float(row["estimated_ns"])
    if sum(value["n"] for value in totals.values()) != expected:
        raise ValueError("Instruction sample totals differ")
    decoded = {m: sampled_instructions(modules[m], pcs) for m, pcs in requested.items()}
    records = []
    missing_lines = 0
    for (storage, boundary, module, pc, name, path, function, site), value in totals.items():
        if not site:
            missing_lines += value["n"]
        records.append((storage, boundary, module, hex(pc), name, *decoded[module][pc], path, function, site,
                        value["n"], round(value["ns"], 4)))
    save(out / "instructions.csv", "storage boundary module address owner offset bytes assembly path "
         "context_function context_site samples estimated_ns", sorted(records, key=lambda row: -row[-1]))
    return dict(addresses=sum(map(len, decoded.values())), samples=expected, without_line=missing_lines)


def lookup(path, addresses):
    if not addresses:
        return {}
    raw = subprocess.check_output(["llvm-symbolizer-22", "--inlines", "--output-style=JSON", "--obj", path],
                                  input="".join(f"{n:#x}\n" for n in addresses), text=True)
    result = {}
    for n, line in zip(addresses, raw.splitlines(), strict=True):
        entry = json.loads(line)
        if int(entry["Address"], 16) != n:
            raise ValueError("Symbolizer returned a different address")
        stack = []
        for frame in entry["Symbol"]:
            file, number = frame["FileName"], frame["Line"]
            where = ""
            if file and number:
                source = Path(file).resolve()
                where = f"{source.relative_to(ROOT) if source.is_relative_to(ROOT) else source}:{number}"
            stack.append((frame["FunctionName"], where))
        result[n] = stack
    return result


def linkage(path):
    """Match actual instruction starts in the executable's procedure linkage table."""
    listing = subprocess.check_output(["llvm-objdump-22", "-d", "--section=.plt", "--no-show-raw-insn", path],
                                      text=True)
    symbols = {}
    label = None
    for line in listing.splitlines():
        if match := re.match(r"^([0-9a-f]+) <(.+)>:$", line):
            label = (hex(int(match[1], 16)), match[2])
        elif label and (insn := re.match(r"^\s*([0-9a-f]+):\s+", line)):
            symbols[int(insn[1], 16)] = label
    return symbols


def resolve(module, debug, addresses):
    owners = functions(module)
    other = functions(debug) if debug else {}
    starts = sorted(owners)
    valid = {n for n, pair in owners.items() if other.get(n) == pair}
    chosen = {}
    for pc in addresses:
        index = bisect_right(starts, pc) - 1
        start = starts[index] if index >= 0 else None
        if start is not None and pc - start < len(owners[start][1]):
            chosen[pc] = start
    frames = lookup(debug, sorted(pc for pc, start in chosen.items() if start in valid))
    stubs = linkage(module) if len(chosen) < len(addresses) else {}
    results = {}
    for pc in addresses:
        if pc not in chosen and pc in stubs:
            entry, label = stubs[pc]
            results[pc] = ("linkage", label, entry, [])
            continue
        start = chosen.get(pc)
        owner = owners[start][0] if start is not None else ""
        chain = frames.get(pc, [])
        # Mismatched code must never inherit source lines from another build.
        if chain and chain[0][1]:
            kind = "source"
        elif not owner:
            kind = "unknown"
        elif debug and start not in valid:
            kind = "different_code"
        else:
            kind = "symbol"
        results[pc] = (kind, owner, hex(start) if start is not None else "", chain)
    return results, (len(owners), len(valid))


def bindings(out, runner, library):
    """Record the loader's actual entry points, including CPU-specific libc aliases."""
    data = subprocess.check_output([runner, library, "--bindings"], text=True)
    entries = defaultdict(lambda: defaultdict(set))
    for row in data.splitlines():
        module, offset, name = row.split("\t")
        entries[module][int(offset, 16)].add(name)
    hashes = {Path(module): digest(module) for module in entries if Path(module).is_absolute()}
    save(out / "bindings.csv", "module address name sha256",
         ((module, hex(address), name, hashes.get(Path(module), ""))
          for module, data in sorted(entries.items()) for address, names in sorted(data.items())
          for name in sorted(names)))
    return entries, hashes


def shared_returns(module, entries, frames):
    """Find a direct branch into a separate leaf that falls through to a return."""
    def instructions(start, end):
        listing = subprocess.check_output(["llvm-objdump-22", "-d", "--no-show-raw-insn",
                                           f"--start-address={start:#x}", f"--stop-address={end:#x}", module],
                                          text=True)
        return [(int(pc, 16), op, arg.strip()) for pc, op, arg in
                re.findall(r"^\s*([\da-f]+):[ \t]+([\w.]+)([^\n]*)$", listing, re.M)]

    candidates = {}
    for entry, end in entries.items():
        blocks = set()
        for pc, op, args in instructions(entry, end):
            target = re.match(r"0x([\da-f]+)\b", args)
            if not (entry <= pc < end and op.startswith("j") and target):
                continue
            begin = int(target[1], 16)
            if entry <= begin < end:
                continue
            for lo, hi in frames:
                if lo in entries or not lo <= begin < hi:
                    continue
                # Disassemble from the FDE start and require an instruction boundary.
                body = instructions(lo, hi)
                seen = False
                for i, (address, mnemonic, _) in enumerate(body):
                    seen |= address == begin
                    if not seen:
                        continue
                    if mnemonic == "retq":
                        stop = body[i + 1][0] if i + 1 < len(body) else hi
                        if begin < stop <= hi:
                            blocks.add((begin, stop))
                        break
                    if mnemonic.startswith(("call", "jmp", "ret", "ud2", "int")):
                        break
        if len(blocks) == 1:
            candidates[entry], = blocks
    return {entry: (a, b) for entry, (a, b) in candidates.items()
            if sum(c < b and a < d for c, d in candidates.values()) == 1}


def transfer_ranges(entries, shared=None):
    """Only sample leaf returns with a single, constant x86-64 unwind rule."""
    ranges = {}
    for module, symbols in entries.items():
        wanted = {start for start, names in symbols.items() if names & TRANSFERS}
        if not wanted:
            continue
        listing = subprocess.check_output(["llvm-dwarfdump-22", "--eh-frame", module], text=True)
        frames = []
        for item in re.split(r"(?m)^(?=[\da-f]+ .*?\b(?:FDE|CIE)\b)", listing):
            match = re.search(r" FDE .*?pc=([\da-f]+)\.\.\.([\da-f]+)", item)
            if match:
                start, end = (int(value, 16) for value in match.groups())
                rules = re.findall(r"^\s*(0x[\da-f]+: .+)$", item, re.M)
                frames.append((start, end, rules))
        safe = []
        rightmost = 0
        frames.sort()
        for i, (start, end, rules) in enumerate(frames):
            isolated = rightmost <= start and (i + 1 == len(frames) or frames[i + 1][0] >= end)
            rightmost = max(rightmost, end)
            if not isolated or start >= end or rules != [f"{start:#x}: CFA=RSP+8: RIP=[CFA-8]"]:
                continue
            safe.append((start, end))
            if start in wanted:
                ranges.setdefault(module, {})[start] = end
        if shared is not None and module in ranges:
            for entry, (begin, end) in shared_returns(module, ranges[module], safe).items():
                shared.setdefault(module, {})[entry] = (begin, end, symbols[entry] & TRANSFERS)
    return ranges


def sample_environment(entries, ranges, shared=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith("MPD_SAMPLE_")}
    for module, intervals in ranges.items():
        for start, end in intervals.items():
            for name in entries[module][start] & TRANSFERS:
                interval = f"{start:x}-{end:x}"
                extra = (shared or {}).get(module, {}).get(start)
                if extra:
                    interval += f":{extra[0]:x}-{extra[1]:x}"
                env["MPD_SAMPLE_" + name] = interval
    return env


def transfer_calls(module):
    """Index the return PC directly after each five-byte call to a known PLT entry."""
    stubs = linkage(module)
    listing = subprocess.check_output(["llvm-objdump-22", "-d", module], text=True)
    calls = {}
    direct = r"^\s*([\da-f]+): e8(?: [\da-f]{2}){4}\s+callq\s+0x([\da-f]+) <(\w+)@plt>$"
    for address, target, name in re.findall(direct, listing, re.M):
        stub = int(target, 16)
        if name in TRANSFERS and stubs.get(stub) == (hex(stub), name + "@plt"):
            pc = int(address, 16)
            calls[pc + 5] = pc, name
    return calls


def external_sites(module, pcs, entries):
    """Require an exact entry address and an unambiguous half-open unwind range."""
    binary = Path(module)
    if not binary.is_absolute() or not binary.is_file():
        return {pc: ("unknown" if module == "unknown" else "external", "", "", []) for pc in pcs}
    symbols = lookup(binary, sorted(pcs))
    listing = subprocess.check_output(["llvm-dwarfdump-22", "--eh-frame", binary], text=True)
    intervals = re.findall(r" FDE .*?pc=([\da-f]+)\.\.\.([\da-f]+)", listing)
    candidates = defaultdict(list)
    ordered = sorted(pcs)
    for left, right in intervals:
        start, end = int(left, 16), int(right, 16)
        for pc in ordered[bisect_right(ordered, start - 1):bisect_right(ordered, end - 1)]:
            candidates[pc].append(start)
    results = {}
    for pc in pcs:
        chain = symbols[pc]
        start = candidates[pc][0] if len(candidates[pc]) == 1 else None
        aliases = entries.get(start)
        if aliases:
            label = "/".join(sorted(aliases))
            results[pc] = ("external_entry", label, hex(start), [(label, "")])
        else:
            results[pc] = ("external", "", hex(start) if start is not None else "", chain)
    return results


def source_context(chain):
    """Keep the offset of a source-bearing caller distinct from an unmapped leaf."""
    return next(((depth, function, where) for depth, (function, where) in enumerate(chain) if where),
                ("", "", ""))


def transfer_report(out, events, sites, timing, runner, library, lines, ranges, shared=None):
    """Keep the caller as context for libc time. Never charge the same sample twice."""
    modules = {"driver": (runner, runner), "parser": (library, lines)}
    calls, selected, status = {}, [], Counter()
    targets = defaultdict(set)
    for index, r in enumerate(events):
        module, pc = r["module"], int(r["address"], 16)
        origin, ret = r.get("return_module", ""), int(r.get("return_pc", "0"), 16)
        kind, start, symbols, *_ = sites.get((module, pc), ("", "", ""))
        names = TRANSFERS.intersection(symbols.split("/")) if kind == "external_entry" else set()
        eligible = names and int(start, 16) <= pc < ranges.get(module, {}).get(int(start, 16), 0)
        extra = False
        if ret and kind == "external" and start:
            shared_names = [aliases for left, right, aliases in (shared or {}).get(module, {}).values()
                            if int(start, 16) <= left <= pc < right]
            if len(shared_names) == 1:
                names = shared_names[0]
                eligible = extra = True
        if bool(origin) != bool(ret) or (ret and (origin not in modules or not eligible)):
            raise ValueError(f"{module}: invalid transfer return at {pc:#x}")
        if not names:
            continue
        state = "unverified" if eligible else "no_range"
        operation, call = "", None
        if ret:
            if origin not in calls:
                calls[origin] = transfer_calls(modules[origin][0])
            candidate = calls[origin].get(ret)
            if candidate and candidate[1] in names:
                call, operation = candidate
                targets[origin].add(call)
                state = "direct"
        # A shared instruction alone is never evidence for a specific transfer.
        if extra and call is None:
            continue
        selected.append((index, r, operation if extra else symbols, state, operation, call, extra))
    sources = {name: resolve(*modules[name], addresses)[0] for name, addresses in targets.items()}
    records, direct = [], {}
    for index, r, symbols, state, operation, call, extra in selected:
        key = r["fixture"], r["storage"], r["boundary"]
        t = timing[key]
        n = int(r["samples"])
        ns = float(t["median_ns"]) * n / int(t["samples"])
        origin = r.get("return_module", "")
        context = ("",) * 6
        if call is not None:
            kind, owner, _, chain = sources[origin][call]
            where = source_context(chain)
            context = (hex(call), kind, owner, " > ".join(name for name, _ in reversed(chain)), *where[1:])
            if owner and kind in ("source", "symbol"):
                direct[index] = (operation, str(modules[origin][0]), call, owner, chain)
        status[state] += n
        records.append((*key, t["workload"], r["phase"], r["module"], r["address"], symbols, state, operation,
                        origin, r.get("return_pc", "0"), *context, "shared" if extra else "entry", n, round(ns, 4)))
    save(out / "transfer-sites.csv", "fixture storage boundary workload phase module address symbols status operation "
         "return_module return_pc call_pc attribution owner path function site range samples estimated_self_ns",
         sorted(records, key=lambda row: -row[-1]))
    return status, direct


def owner_report(out, events, timing, sites, stacks, runner, library, callers, direct):
    """Assign each observation once. An active driver call can explain a stripped libc instruction."""
    records, totals = [], defaultdict(Counter)
    evidence, accounted = Counter(), Counter()
    for index, r in enumerate(events):
        key = r["fixture"], r["storage"], r["boundary"]
        t = timing[key]
        module, pc = r["module"], int(r["address"], 16)
        kind, _, owner, *_ = sites[module, pc]
        chain = stacks[module, pc]
        operation = r["operation"]
        if operation:
            reason = "driver_call"
            module, pc = str(runner), int(r["origin"], 16)
            chain = callers[pc]
            owner = chain[-1][0] or chain[0][0]
        elif index in direct:
            reason = "transfer_call"
            operation, module, pc, owner, chain = direct[index]
        elif owner and kind in ("linkage", "external_entry"):
            reason = kind
        elif owner and Path(module) in (runner, library):
            reason = "instruction"
        else:
            reason, module, pc, owner, chain = "unassigned", "", None, "", []
        weight = int(r["samples"])
        ns = float(t["median_ns"]) * weight / int(t["samples"])
        evidence[reason] += weight
        accounted[key] += weight
        fields = (*key[1:], t["workload"], r["phase"], reason, module, owner, operation)
        path = " > ".join(name for name, _ in reversed(chain)) or owner
        records.append((index + 1, key[0], *fields, hex(pc) if pc is not None else "", path,
                        *source_context(chain)[1:], weight, round(ns, 4)))
        totals[fields]["n"] += weight
        totals[fields]["ns"] += ns
    if accounted != {k: int(t["samples"]) for k, t in timing.items()}:
        raise ValueError("Owner sample totals differ from the per-fixture profile")
    columns = "storage boundary workload phase evidence owner_module owner operation "
    save(out / "owners.csv", "record fixture " + columns + "owner_pc path context_function context_site "
         "samples estimated_ns", records)
    save(out / "owner-totals.csv", columns + "samples estimated_ns",
         ((*k, value["n"], round(value["ns"], 4)) for k, value in
          sorted(totals.items(), key=lambda pair: -pair[1]["ns"])))
    return evidence


def workload_costs(out, runner, library):
    """Partition existing sample weights without changing the measured snapshot or prepared times."""
    def key(row):
        return row["fixture"], row["storage"], row["boundary"], row["workload"]

    timing = {key(r): r for r in read(out / "timing.csv")}
    shares, totals = defaultdict(Counter), defaultdict(Counter)
    buckets = ("parser", "driver", "external", "unassigned")
    for i, row in enumerate(read(out / "owners.csv"), 1):
        k = key(row)
        t = timing.get(k)
        weight = int(row["samples"])
        if not t or int(row["record"]) != i or weight <= 0:
            raise ValueError(f"{i}: invalid owner identity")
        expected = float(t["median_ns"]) * weight / int(t["samples"])
        if abs(float(row["estimated_ns"]) - expected) > 0.00006:
            raise ValueError(f"{i}: inconsistent owner weight")
        module, evidence = row["owner_module"], row["evidence"]
        bucket = {str(runner): "driver", str(library): "parser", "": "unassigned"}.get(module, "external")
        if ((evidence == "unassigned") != (bucket == "unassigned")
                or (evidence == "driver_call" and bucket != "driver")
                or (evidence in ("instruction", "transfer_call") and bucket not in ("parser", "driver"))):
            raise ValueError(f"{i}: inconsistent owner module")
        shares[k][bucket] += weight
        totals[k[2]][bucket] += weight
    records = []
    for k, row in timing.items():
        count, elapsed = int(row["samples"]), float(row["median_ns"])
        if count <= 0 or count != shares[k].total():
            raise ValueError(f"{k}: different owner sample totals")
        fields = []
        for group in buckets:
            n = shares[k][group]
            fields.extend((n, round(elapsed * n / count, 4), round(100 * n / count, 4)))
        records.append((*k, elapsed, count, *fields))
    columns = " ".join(f"{group}_{unit}" for group in buckets for unit in ("samples", "ns", "pct"))
    save(out / "owner-breakdown.csv", "fixture storage boundary workload median_ns samples " + columns, records)
    return dict(totals)


def attribute(out, runner, library, lines, entries=None, ranges=None, shared=None):
    events = read(out / "addresses.csv")
    times = read(out / "timing.csv")
    by_module = defaultdict(set)
    for row in events:
        by_module[row["module"]].add(int(row["address"], 16))
    sites, frames, coverage, locations, stacks = {}, [], {}, {}, {}
    for module, pcs in sorted(by_module.items()):
        binary = Path(module)
        if binary == library or binary == runner:
            info, counts = resolve(binary, lines if binary == library else runner, pcs)
            coverage[module] = dict(functions=counts[0], identical=counts[1])
        else:
            info = external_sites(module, pcs, (entries or {}).get(module, {}))
        for pc, (kind, owner, start, chain) in sorted(info.items()):
            key = module, pc
            name, line = chain[0] if chain else (owner, "")
            caller = chain[1][0] if len(chain) > 1 else ""
            sites[key] = (kind, start, owner, name or owner, line, caller)
            stacks[key] = chain
            locations[key] = source_context(chain)
            frames.extend((module, hex(pc), depth, *frame) for depth, frame in enumerate(chain))
    save(out / "functions.csv", "module address attribution start owner function site caller",
         ((module, hex(pc), *item) for (module, pc), item in sites.items()))
    save(out / "inline-frames.csv", "module address depth function site", frames)

    def key(r):
        return r["fixture"], r["storage"], r["boundary"]

    timing = {key(r): r for r in times}
    if not timing or len(timing) != len(times):
        raise ValueError("Missing or repeated timing")
    excluded = Counter()
    for r in read(out / "outside-batch.csv"):
        if r["phase"] != "outside-batch" or int(r["samples"]) <= 0 or key(r) not in timing:
            raise ValueError("Invalid sample outside a timed batch")
        excluded[key(r)] += int(r["samples"])
    if any(excluded[k] != int(t["outside_batch"]) for k, t in timing.items()):
        raise ValueError("Out-of-batch sample totals differ")
    origins = {int(r["origin"], 16) for r in events if r["operation"]}
    callers = lookup(runner, sorted(origins))
    save(out / "driver-frames.csv", "origin depth function site",
         ((hex(pc), depth, *frame) for pc, chain in sorted(callers.items()) for depth, frame in enumerate(chain)))
    operations = Counter()
    accounted, status, resolution = Counter(), Counter(), Counter()
    observations, unresolved = [], []
    driver_calls = []
    groups, phases = defaultdict(Counter), defaultdict(Counter)
    for r in events:
        k = key(r)
        t = timing[k]
        amount = int(r["samples"])
        if (amount <= 0 or r["phase"] in ("", "outside-batch") or
                (k[2] == "prepared" and r["phase"] != t["workload"])):
            raise ValueError(f"{k}: invalid sample phase")
        operation, origin = r["operation"], int(r["origin"], 16)
        if bool(operation) != bool(origin) or (operation and operation not in DRIVER_CALLS):
            raise ValueError(f"{k}: incomplete driver call")
        request = ("",) * 8
        if operation:
            chain = callers[origin]
            if not chain or not chain[0][0]:
                raise ValueError(f"{k}: unmapped driver call at {origin:#x}")
            request = (operation, hex(origin), *chain[0], " > ".join(name for name, _ in reversed(chain)),
                       *source_context(chain))
            operations[operation] += amount
        address = r["module"], int(r["address"], 16)
        site = sites[address]
        context = locations[address]
        status[site[0]] += amount
        accounted[k] += amount
        cost = float(t["median_ns"]) * amount / int(t["samples"])
        if site[4]:
            label = "source"
        elif context[2]:
            label = "caller_source"
        elif site[3]:
            label = "function"
        elif site[0] == "unknown":
            label = "unknown"
        else:
            label = "module"
        resolution[label] += amount
        observation = (*k, t["workload"], r["phase"], r["module"], hex(address[1]),
                       *site, label, *context, *request, amount, round(cost, 4))
        observations.append(observation)
        if operation:
            driver_calls.append(observation)
        if label in ("unknown", "module") or site[0] == "different_code":
            unresolved.append(observation)
        # An inline chain explains a single sample. Only its leaf is charged.
        for item in (groups[k[1], k[2], t["workload"], r["phase"], r["module"], *site], phases[*k, r["phase"]]):
            item["ns"] += cost
            item["n"] += amount
    if accounted.keys() != timing.keys() or any(accounted[k] != int(t["samples"]) for k, t in timing.items()):
        raise ValueError("Sample totals differ from the per-fixture profile")
    columns = ("fixture storage boundary workload phase module address attribution start owner function site caller "
               "resolution context_depth context_function context_site operation origin driver_function driver_site "
               "driver_path driver_context_depth driver_context_function driver_context_site samples estimated_self_ns")
    for name, rows in (("observations", observations), ("unresolved", unresolved), ("driver-calls", driver_calls)):
        save(out / (name + ".csv"), columns, sorted(rows, key=lambda row: -row[-1]))
    for filename, title, source in (
            ("hotspots", "storage boundary workload phase module attribution start owner function site caller", groups),
            ("phases", "fixture storage boundary phase", phases)):
        save(out / (filename + ".csv"), title + " samples estimated_self_ns",
             ((*k, value["n"], round(value["ns"], 4)) for k, value in
              sorted(source.items(), key=lambda pair: -pair[1]["ns"])))
    transfers, direct = transfer_report(out, events, sites, timing, runner, library, lines, ranges or {}, shared)
    owners = owner_report(out, events, timing, sites, stacks, runner, library, callers, direct)
    return {"symbols": coverage, "samples": status, "resolution": resolution, "measurements": len(times),
            "transfer_samples": transfers, "owner_samples": owners,
            "owner_breakdown": workload_costs(out, runner, library),
            "driver_samples": operations, "outside_batch": excluded.total()}


def build_lines(release, out, cc, jobs):
    """Build DWARF separately. Recover code affected by debug-only unwind directives on Clang 22."""
    import platform
    import shlex
    from native_corpus import NATIVE

    flags = "-O3 -DNDEBUG -gline-tables-only"
    subprocess.run(["cmake", "-S", NATIVE, "-B", out, "-G", "Unix Makefiles", f"-DCMAKE_C_COMPILER={cc}",
                    "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
                    f"-DCMAKE_C_FLAGS_RELEASE={flags}"], check=True)
    subprocess.run(["cmake", "--build", out, "--parallel", str(jobs), "--target", "mpdparser_c"], check=True)
    debug = out / "libmpdparser_c.so"
    if platform.machine() != "x86_64" or text_section(release) == text_section(debug):
        return debug

    # CFI pseudo instructions can change late x86 LEA selection. Retain all
    # debug locations while replaying that pass without CFI. Never load the
    # replay as a library. Only byte-identical functions supply source lines.
    commands = json.loads((out / "compile_commands.json").read_text())
    link = shlex.split((out / "CMakeFiles/mpdparser_c.dir/link.txt").read_text())
    fixes = []
    for item in commands:
        cmd = shlex.split(item["command"])
        name = cmd[cmd.index("-o") + 1]
        if name not in link or not (release.parent / name).is_file():
            continue
        target = text_section(release.parent / name)
        if text_section(out / name) == target:
            continue
        obj = out / (name + ".replay.o")
        mir = out / (name + ".mir")
        cmd[cmd.index("-o") + 1] = str(mir)
        cmd.extend(["-mllvm", "-stop-before=x86-fixup-leas"])
        subprocess.run(cmd, cwd=out, check=True)
        body = mir.read_text().splitlines(keepends=True)
        mir.write_text("".join(line for line in body if "CFI_INSTRUCTION" not in line))
        subprocess.run(["llc-22", "-O3", "-start-before=x86-fixup-leas", "-filetype=obj",
                        "-relocation-model=pic", mir, "-o", obj], cwd=out, check=True)
        if text_section(obj) == target:
            fixes.append(name)
            link[link.index(name)] = str(obj)
    if fixes:
        replay = out / "lines-only.so"
        link[link.index("-o") + 1] = str(replay)
        subprocess.run(link, cwd=out, check=True)
        if text_section(replay) == text_section(release) and functions(replay) == functions(release):
            print("Matched all Release instructions using line tables from", *fixes)
            return replay
    return debug
