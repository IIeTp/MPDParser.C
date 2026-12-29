"""Verify sampled x86-64 parser call sites independently of the counting binary."""
from bisect import bisect_right
from collections import Counter
import re
import subprocess

from native_corpus import HISTORY_APIS, HISTORY_PHASES, NATIVE, read, save
from native_lines import functions, resolve


def frame_intervals(listing, release, unwind):
    """Keep only complete matching functions with a simple, explicit RSP return rule."""
    intervals, seen = [], set()
    for item in re.split(r"(?m)^(?=[\da-f]+ .*?\b(?:FDE|CIE)\b)", listing):
        bounds = re.search(r" FDE .*?pc=([\da-f]+)\.\.\.([\da-f]+)", item)
        if not bounds:
            continue
        start, end = (int(v, 16) for v in bounds.groups())
        if start not in release or release[start] != unwind.get(start) or end - start != len(release[start][1]):
            continue
        if start in seen:
            raise ValueError(f"{start:#x}: duplicate frame description")
        seen.add(start)
        states = [(int(pc, 16), expr) for pc, expr in re.findall(r"(?m)^[ \t]*0x([\da-f]+):[ \t]*(.*)$", item)]
        if not states or states[0][0] != start:
            continue
        for (lo, expr), (hi, _) in zip(states, [*states[1:], (end, "")], strict=True):
            if not start <= lo < hi <= end:
                raise ValueError(f"{start:#x}: invalid frame state interval")
            rule = re.fullmatch(r"CFA=RSP\+(\d+): (?:[^,]+, )*RIP=\[CFA-8\]", expr)
            if not rule or expr.count("RIP=") != 1:
                continue
            cfa = int(rule[1])
            if 8 <= cfa <= 2**32 and cfa % 8 == 0:
                intervals.append((lo, hi, cfa - 8, start, release[start][0]))
    intervals.sort()
    previous_end = 0
    for lo, hi, *_ in intervals:
        if lo < previous_end:
            raise ValueError("Overlapping frame intervals")
        previous_end = hi
    if not intervals:
        raise ValueError("No matching parser frame rules")
    return intervals


def frame_table(out, library, companion):
    listing = subprocess.check_output(["llvm-dwarfdump-22", "--eh-frame", companion], text=True)
    rules = frame_intervals(listing, functions(library), functions(companion))
    save(out / "frame-rules.csv", "start end return_offset entry owner",
         ((hex(lo), hex(hi), off, hex(entry), name) for lo, hi, off, entry, name in rules))
    # Compile a private table into the sampler. The timed driver and library stay unchanged.
    header = out / "frame-rules.h"
    with header.open("w") as stream:
        stream.write("static const struct { _Atomic(uintptr_t) lo, hi, offset; } frame_rules[] = {\n")
        for lo, hi, off, *_ in rules:
            stream.write(f"    {{{lo}, {hi}, {off}}},\n")
        stream.write("};\n")
    return header


def build_frames(out, library, cc, jobs):
    folder = out / "unwind"
    subprocess.run(["cmake", "-S", NATIVE, "-B", folder, f"-DCMAKE_C_COMPILER={cc}", "-DCMAKE_BUILD_TYPE=Release",
                    "-DCMAKE_C_FLAGS_RELEASE=-O3 -DNDEBUG -fasynchronous-unwind-tables"], check=True)
    subprocess.run(["cmake", "--build", folder, "--parallel", str(jobs), "--target", "mpdparser_c"], check=True)
    companion = folder / "libmpdparser_c.so"
    return companion, frame_table(out, library, companion)


def return_calls(listing, entries, returns):
    """Only accept a disassembled call whose exact encoding ends at the recorded return address."""
    starts = sorted(pc for pc, _ in entries.values())
    keys = {pc: key for key, (pc, _) in entries.items()}
    calls = {}
    pattern = (r"(?m)^[ \t]*([\da-f]+):[ \t]+([\da-f]{2}(?: [\da-f]{2})*)"
               r"[ \t]+callq[ \t]+(0x[\da-f]+\b|\*)")
    for address, raw, target in re.findall(pattern, listing):
        pc = int(address, 16)
        data = bytes.fromhex(raw)
        ret = pc + len(data)
        if ret not in returns:
            continue
        index = bisect_right(starts, pc) - 1
        if index < 0 or ret in calls:
            raise ValueError(f"{ret:#x}: missing or duplicate caller")
        start = starts[index]
        caller = keys[start]
        expected = entries[caller][1][pc - start:ret - start]
        if data != expected:
            raise ValueError(f"{pc:#x}: call differs from the measured library")
        entry = None
        if target != "*":
            entry = int(target, 16)
            if len(data) != 5 or data[0] != 0xe8 or ret + int.from_bytes(data[1:], "little", signed=True) != entry:
                raise ValueError(f"{pc:#x}: invalid direct call")
        elif data[0] == 0xe8:
            raise ValueError(f"{pc:#x}: unexpected indirect call")
        calls[ret] = pc, caller, entry
    return calls


def plt_targets(listing, relocations, names):
    """Identify a static PLT destination. The loader can interpose a different function."""
    slots, targets = {}, {}
    for row in relocations.splitlines():
        fields = row.split()
        if len(fields) != 7 or fields[2] != "R_X86_64_JUMP_SLOT" or fields[5:] != ["+", "0"]:
            continue
        slot, entry = int(fields[0], 16), int(fields[3], 16)
        if slot in slots:
            raise ValueError(f"{slot:#x}: duplicate PLT relocation")
        slots[slot] = entry, fields[4]
    pattern = (r"(?m)^([\da-f]+) <(\w+)@plt>:\s+([\da-f]+):[ \t]+ff 25 ((?:[\da-f]{2} ){3}[\da-f]{2})"
               r"[ \t]+jmpq[ \t]+\*[^\n]*# 0x([\da-f]+)\b")
    for start, label, address, displacement, dest in re.findall(pattern, listing):
        pc = int(address, 16)
        slot = pc + 6 + int.from_bytes(bytes.fromhex(displacement), "little", signed=True)
        if pc != int(start, 16) or pc in targets or slot != int(dest, 16):
            raise ValueError(f"{pc:#x}: inconsistent PLT jump")
        entry, name = slots.get(slot, (0, ""))
        if entry and names.get(entry) == name == label:
            targets[pc] = entry
    return targets


def describe_return(call, entry, names, stubs, symbols):
    """Explain a return address without assigning an unverified caller."""
    if not call:
        return ("unknown",) + ("",) * 7
    pc, caller, target = call
    _, owner, _, frames = symbols[pc]
    if caller[1] != owner:
        raise ValueError(f"{pc:#x}: return site differs from symbol table")
    function, location = frames[0] if frames else ("", "")
    if target is None:
        kind = "indirect"
    elif target in stubs:
        kind = "plt_match" if stubs[target] == entry else "plt_other"
    elif target in names:
        kind = "other_entry"
    else:
        kind = "unknown_target"
    return (kind, hex(pc), *caller, function, location, hex(target) if target is not None else "",
            names.get(stubs.get(target, target), ""))


def entry_jumps(listing, entries, rules):
    """Find explicit relative branches to other function entries in the measured image."""
    starts = {pc: (name, data) for (_, name), (pc, data) in entries.items()}
    addresses = sorted(starts)
    bounds = [lo for lo, *_ in rules]
    branches, seen = {}, set()
    pattern = (r"(?m)^[ \t]*([\da-f]+):[ \t]+([\da-f]{2}(?: [\da-f]{2})*)"
               r"[ \t]+(j[a-z]+)[ \t]+0x([\da-f]+)\b")
    for address, raw, mnemonic, dest in re.findall(pattern, listing):
        pc, target = int(address, 16), int(dest, 16)
        if target not in starts:
            continue
        i = bisect_right(addresses, pc) - 1
        if i < 0 or addresses[i] == target:
            continue
        start = addresses[i]
        name, code = starts[start]
        data = bytes.fromhex(raw)
        offset = pc - start
        if pc in seen or data != code[offset:offset + len(data)]:
            raise ValueError(f"{pc:#x}: duplicate jump or bytes differ from the measured library")
        seen.add(pc)
        short = len(data) == 2 and (data[0] == 0xeb or 0x70 <= data[0] <= 0x7f)
        near = ((len(data) == 5 and data[0] == 0xe9)
                or (len(data) == 6 and data[0] == 0x0f and 0x80 <= data[1] <= 0x8f))
        if not (short or near):
            continue
        conditional = data[0] not in (0xeb, 0xe9)
        end = pc + len(data)
        displacement = int.from_bytes(data[-1 if short else -4:], "little", signed=True)
        if end + displacement != target or conditional != (mnemonic != "jmp"):
            raise ValueError(f"{pc:#x}: invalid relative branch")
        # A sibling call can reuse the saved return address only after
        # restoring the caller's stack. Require the rule for the entire jump.
        index = bisect_right(bounds, pc) - 1
        restored = index >= 0 and end <= rules[index][1] and rules[index][2:] == (start, name, 0)
        branches.setdefault((start, target), []).append((pc, conditional, restored))
    return branches


def match_paths(parents, edges, inline, collect_ids=True):
    """Compare object and symbol for every step immediately preceding the sampled function."""
    matched, ids = set(), set()
    all_paths = set()
    for group, nested in ((edges, False), (inline, True)):
        for (root, path), item in group:
            all_paths.add((root, path))
            if path[-1 - len(parents):-1] == parents:
                matched.add((root, path))
                if collect_ids:
                    ids.add(item if nested else item["id"])
    path = ""
    if len(matched) == 1:
        root, steps = next(iter(matched))
        path = " > ".join([root, *(name for unit, name in steps)])
    return len(all_paths), len(matched), path, " ".join(sorted(ids, key=int))


def compatible_paths(caller, edges, inline):
    """Keep the possible counted paths separate from the observed one-level caller."""
    return match_paths((caller,), edges, inline, collect_ids=False)[:3]


def source_paths(target, caller, frames, edges, inline, contexts):
    """Compare complete source frames at the call site across different inlining choices."""
    if frames[-1][0] != caller[1] or any(not name or not site for name, site in frames):
        raise ValueError("Incomplete inline caller sequence")
    expected = tuple((caller[0], name, site) for name, site in reversed(frames))
    matches, ids = set(), set()
    for group, nested in ((edges, False), (inline, True)):
        for (root, _), item in group:
            evidence = item if nested else item["id"]
            current, blocks = evidence, []
            # counted_paths has already checked the parent chain and its phase.
            while current != "0":
                current, block = contexts[(*target[:2], current)]
                blocks.append(block)
            if nested:
                # The outgoing call lies inside the inline. Only the enclosing
                # source frames lead to the sampled function.
                positions = [i for i, frame in enumerate(blocks[0]) if i and frame[:2] == target[-2:]]
                if len(positions) != 1:
                    continue
                blocks[0] = blocks[0][:positions[0]]
            chain = tuple(frame for block in reversed(blocks) for frame in block)
            if chain[-len(expected):] == expected and all(name for _, name, _ in chain):
                matches.add((root, tuple(step[:2] for step in chain)))
                ids.add(evidence)
    path = ""
    if len(matches) == 1:
        root, steps = next(iter(matches))
        path = " > ".join([root, *(name for unit, name in steps), target[-1]])
    return (" > ".join(name for _, name, _ in expected), len(matches), path, " ".join(sorted(ids, key=int)))


def history_report(out, events, owners, calls, symbols, work):
    """Keep synchronous source requests distinct from the driver or libc instructions they interrupt."""
    groups, requests = {}, {}
    for row in work:
        op = row["operation"]
        if not op.startswith("history.") or op == "history.full":
            continue
        path = row["path"].split(" > ")
        apis = [name for name in path if name in HISTORY_APIS]
        if len(apis) != 1 or op not in ("history.request", "history.sequential", "history.backward", "history.forward"):
            raise ValueError(f"{row['fixture']}: unknown history request")
        key = row["fixture"], row["storage"], apis[0]
        totals = requests.setdefault((*key, row["phase"], row["parent_id"], row["path"]), Counter())
        n, size = int(row["count"]), int(row["bytes"])
        if op == "history.request":
            totals.update(requests=n, requested=size)
            continue
        totals.update(actual=n, read=size)
        phase = HISTORY_PHASES[0 if op == "history.sequential" else 1]
        group = groups.setdefault((*key, phase), Counter())
        group.update(requests=n, read=size)
    if any(v["requests"] != v["actual"] or v["requested"] < v["read"] for v in requests.values()):
        raise ValueError("Incomplete history requests in counting paths")

    sites, states = [], Counter()
    for i, (e, owner) in enumerate(zip(events, owners, strict=True), 1):
        api, ret = e["history_api"], int(e["history_return"], 16)
        if not api and not ret and e["phase"] not in HISTORY_PHASES:
            continue
        key = e["fixture"], e["storage"], api, e["phase"]
        if (key not in groups or ret <= 0 or e["boundary"] != "snapshot" or int(owner["record"]) != i
                or any(e[k] != owner[k] for k in ("fixture", "storage", "phase", "boundary", "samples"))):
            raise ValueError(f"{i}: history sample differs from recorded requests")
        count, ns = int(e["samples"]), float(owner["estimated_ns"])
        groups[key].update(samples=count, ns=ns)
        context = ("unknown",) + ("",) * 5
        if ret in calls:
            pc, (obj, name), target = calls[ret]
            _, symbol, _, frames = symbols[pc]
            if name != symbol:
                raise ValueError(f"{i}: history call differs from parser symbols")
            # An indirect call is evidence of a compatible site, not its dynamic destination.
            status = "indirect" if target is None else "other_target"
            context = (status, hex(pc), obj, name, *(frames[0] if frames else ("", "")))
        states[context[0]] += count
        sites.append((i, *key, hex(ret), *context, owner["owner"], owner["operation"], count, ns))
    fields = "fixture storage api phase "
    save(out / "history-sites.csv", "record " + fields + "return_pc status call_pc object owner function site "
         "sample_owner operation samples estimated_ns", sites)
    save(out / "history-callbacks.csv", fields + "requests read_bytes samples estimated_ns",
         ((*key, v["requests"], v["read"], v["samples"], round(v["ns"], 4)) for key, v in sorted(groups.items())))
    return dict(requests=sum(v["requests"] for v in groups.values()), read_bytes=sum(v["read"] for v in groups.values()),
                samples=states.total(), sites=states, unsampled=sum(not v["samples"] for v in groups.values()))


def caller_report(out, library, lines, release, paths, inlined, contexts, prepared=None):
    events = read(out / "addresses.csv")
    owners = read(out / "owners.csv")
    rules = [(int(r["start"], 16), int(r["end"], 16), int(r["entry"], 16), r["owner"], int(r["return_offset"]))
             for r in read(out / "frame-rules.csv")]
    starts = [lo for lo, *_ in rules]
    returns = {int(r["parent_pc"], 16) for r in events} - {0}
    returns.update(int(r["history_return"], 16) for r in events if r.get("history_api"))
    listing = subprocess.check_output(["llvm-objdump-22", "-d", "-j", ".text", library], text=True)
    calls = return_calls(listing, release, returns)
    jumps = entry_jumps(listing, release, rules)
    jump_rows, jump_status = [], Counter()
    symbols, _ = resolve(library, lines, {pc for pc, *_ in calls.values()})
    by_address = {pc: key for key, (pc, _) in release.items()}
    names = {pc: key[1] for pc, key in by_address.items()}
    stubs = plt_targets(subprocess.check_output(["llvm-objdump-22", "-d", "-j", ".plt", library], text=True),
                        subprocess.check_output(["llvm-readelf-22", "-rW", library], text=True), names)
    unresolved, details = Counter(), []
    status, report = Counter(), []
    boundaries = {"snapshot": (Counter(), Counter(), Counter())}
    if prepared is not None:
        boundaries["prepared"] = (Counter(), Counter(), Counter())
    site_rows = []
    site_paths = {name: {"plt_match": Counter(), "indirect": Counter()} for name in boundaries}
    for record, (event, owner) in enumerate(zip(events, owners, strict=True), 1):
        pc = int(event["address"], 16)
        ret = int(event["parent_pc"], 16)
        if (int(owner["record"]) != record or any(event[k] != owner[k] for k in
                ("fixture", "storage", "boundary", "phase", "samples"))):
            raise ValueError(f"{record}: sampled owner differs from address record")
        boundary = event["boundary"]
        if boundary not in ("snapshot", "prepared"):
            raise ValueError(f"{record}: unexpected sampling boundary")
        if (boundary == "prepared" and prepared is not None
                and prepared.get((event["fixture"], event["storage"])) != event["phase"]):
            raise ValueError(f"{record}: no matching prepared workload")
        if (event["module"] != str(library) or owner["evidence"] != "instruction"
                or owner["owner_module"] != str(library)):
            if ret:
                raise ValueError(f"{record}: unexpected parser return")
            continue
        i = bisect_right(starts, pc) - 1
        covered = i >= 0 and pc < rules[i][1]
        if covered:
            _, _, entry, name, _ = rules[i]
            key = by_address[entry]
            if name != owner["owner"] or name != key[1] or int(owner["owner_pc"], 16) != pc:
                raise ValueError(f"{record}: sampled owner differs from frame rule")
        if ret and not covered:
            raise ValueError(f"{pc:#x}: return without matching frame rule")
        state = "no_return" if covered else "no_rule"
        context = ("",) * 5
        candidates = ("",) * 3
        source = ("",) * 4
        weight = int(event["samples"])
        if ret:
            state = "unverified"
            call = calls.get(ret)
            if call and call[2] == entry:
                site, caller, _ = call
                _, symbol, _, frames = symbols[site]
                if symbol != caller[1]:
                    raise ValueError(f"{site:#x}: call owner differs from symbol table")
                function, location = frames[0] if frames else ("", "")
                context = (hex(site), *caller, function, location)
                state = "direct"
                if boundary in boundaries:
                    paths_checked, expanded, _ = boundaries[boundary]
                    target = (event["fixture"], event["storage"], event["phase"], *key)
                    edges, inline = paths.get(target, []), inlined.get(target, [])
                    candidates = compatible_paths(caller, edges, inline)
                    before, after, _ = candidates
                    result = ("no_match" if not after else "unique" if before == 1 else "narrowed" if after == 1
                              else "partial" if after < before else "ambiguous")
                    paths_checked[result] += weight
                    # The counting build can retain inline frames between the machine
                    # caller and the sampled function. Keep that evidence separate.
                    if after != 1:
                        reason = "missing_frames"
                        if frames and all(name and site for name, site in frames):
                            source = source_paths(target, caller, frames, edges, inline, contexts)
                            count = source[1]
                            reason = "unique" if count == 1 else "multiple" if count else "no_match"
                        expanded[reason] += weight
            else:
                reason = describe_return(call, entry, names, stubs, symbols)
                unresolved[reason[0]] += weight
                details.append((record, event["parent_pc"], *reason, owner["owner"], weight, owner["estimated_ns"]))
                # The loader or a function pointer chooses the destination.
                # Even a unique source match leaves the return unverified.
                if reason[0] in ("plt_match", "indirect") and boundary in boundaries:
                    site, caller, _ = call
                    target = (event["fixture"], event["storage"], event["phase"], *key)
                    edges, inline = paths.get(target, []), inlined.get(target, [])
                    match = match_paths((caller,), edges, inline)
                    frames = symbols[site][3]
                    location = ("",) * 4
                    label = "missing_frames"
                    if frames and all(name and loc for name, loc in frames):
                        location = source_paths(target, caller, frames, edges, inline, contexts)
                        label = "unique" if location[1] == 1 else "multiple" if location[1] else "no_match"
                    site_paths[boundary][reason[0]][label] += weight
                    site_rows.append((record, boundary, reason[0], hex(site), *caller, hex(entry), *key,
                                      *match, *location, weight, owner["estimated_ns"]))
                if reason[0] == "other_entry":
                    _, caller, via = call
                    steps = jumps.get((via, entry), ())
                    sites = " ".join(hex(addr) for addr, _, _ in steps)
                    conditional = " ".join(hex(addr) for addr, cond, _ in steps if cond)
                    restored = [hex(addr) for addr, _, ok in steps if ok]
                    kind = ("no_jump" if not steps else "no_rule" if not restored else
                            "single" if len(restored) == 1 else "multiple")
                    jump_status[kind] += weight
                    match = ("",) * 4
                    if restored and boundary in boundaries:
                        jump_paths = boundaries[boundary][2]
                        target = (event["fixture"], event["storage"], event["phase"], *key)
                        match = match_paths((caller, by_address[via]), paths.get(target, []), inlined.get(target, []))
                        jump_paths["unique" if match[1] == 1 else "multiple" if match[1] else "no_match"] += weight
                    jump_rows.append((record, hex(via), *by_address[via], hex(entry), *key, kind, sites,
                                      conditional, " ".join(restored), *match, weight, owner["estimated_ns"]))
        status[state] += weight
        report.append((record, event["fixture"], event["storage"], event["boundary"], event["phase"],
                       event["address"], owner["owner"], state, event["parent_pc"], *context, *candidates,
                       weight, owner["estimated_ns"], *source))
    save(out / "parser-callers.csv", "record fixture storage boundary phase address owner status return_pc call_pc "
         "caller_object caller caller_function caller_site paths matching_paths compatible_path samples estimated_ns "
         "source_callers source_matches source_path evidence_ids",
         report)
    for boundary, (paths_checked, expanded, _) in boundaries.items():
        if expanded.total() != sum(paths_checked[k] for k in ("no_match", "partial", "ambiguous")):
            raise ValueError(f"{boundary}: unmatched path totals differ")
    if prepared is not None and sum(c[0].total() for c in boundaries.values()) != status["direct"]:
        raise ValueError("Direct caller totals differ across boundaries")
    if unresolved.total() != status["unverified"]:
        raise ValueError("Unverified return totals differ")
    save(out / "parser-returns.csv", "record return_pc kind call_pc site_object site_owner site_function site "
         "target_pc symbol sampled samples estimated_ns", details)
    if prepared is not None:
        for kind in ("plt_match", "indirect"):
            if sum(group[kind].total() for group in site_paths.values()) != unresolved[kind]:
                raise ValueError(f"{kind}: source evidence differs from return totals")
    save(out / "parser-site-paths.csv", "record boundary kind call_pc site_object site_owner sampled_entry "
         "sampled_object sampled paths matching_paths compatible_path evidence_ids source_callers source_matches "
         "source_path source_ids samples estimated_ns", site_rows)
    if jump_status.total() != unresolved["other_entry"]:
        raise ValueError("Jump evidence differs from return totals")
    save(out / "parser-jumps.csv", "record target_pc target_object symbol sampled_entry sampled_object sampled "
         "status sites conditional stack_matches paths matching_paths compatible_path evidence_ids samples estimated_ns",
         jump_rows)
    result = dict(intervals=len(rules), functions=len({k[2] for k in rules}), samples=status,
                  unverified=unresolved, entry_jumps=jump_status, site_paths=site_paths)
    if events and "history_api" in events[0]:
        result["history"] = history_report(out, events, owners, calls, symbols, read(out / "work.csv"))
    for boundary, (paths_checked, expanded, jump_paths) in boundaries.items():
        prefix = "" if boundary == "snapshot" else "prepared_"
        result[boundary] = paths_checked
        result[prefix + "expanded"] = expanded
        result[prefix + "jump_paths"] = jump_paths
    return result
