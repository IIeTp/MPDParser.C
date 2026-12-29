"""Contract checks for the native profiler and automatic comparison."""
import argparse
from collections import Counter
import io
from pathlib import Path
import runpy
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch

import native_batch as batch
import native_callers as callers
import native_corpus as corpus
import native_heap as heap
import native_layout as layout
import native_lines as lines
import native_schedule as schedule
import native_work as work


class ProfileTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.out = Path(directory.name)

    def test_batch_clocks_include_cpu_work_on_all_threads(self):
        result = batch.comparison([(300, 300), (100, 310), (300, 300)])
        self.assertTrue(result["accepted"])
        self.assertEqual(result["speedup"], 3)
        self.assertEqual(result["cpu_per_wall"], 3.1)
        self.assertFalse(batch.comparison([(300, 200), (100, 310), (300, 300)])["accepted"])
        self.assertFalse(batch.comparison([(300, 300), (100, 310), (330, 330)])["accepted"])

    def test_batch_report_rejects_reordering_missing_workers_and_incorrect_memory(self):
        text = ("fixture\ta.mpd\t0\t50\t100\nfixture\tb.m3u8\t4\t60\t10\n"
                "sample\t0\t2\t30\t50\nsample\t1\t2\t20\t36\nmemory\t110\t110\t20\t500\n")
        rows = ["a.mpd", "b.m3u8"]
        buffers, samples, memory = batch.parse_metrics(text, rows, 4, 1)
        self.assertEqual(buffers[1], ("b.m3u8", 4, 60, 10))
        self.assertEqual(samples, [(30, 50), (20, 36)])
        self.assertEqual(memory, (110, 110, 20, 500))
        for before, after in (("a.mpd", "b.m3u8"), ("\t2\t", "\t1\t"), ("\t110\t", "\t10\t"),
                              ("\t20\t36", "\t0\t36"), ("\t4\t60", "\t0\t60")):
            with self.subTest(before=before), self.assertRaises(ValueError):
                batch.parse_metrics(text.replace(before, after), rows, 4, 1)

    def test_media_storage_reconciles_slots_text_and_row_columns_with_heap_events(self):
        memory = dict(workload="hls_packed_media", source=0, workspace=112, peak=112, source_peak=0,
                      workspace_peak=112, growth_calls=2, peak_phase="size")
        empty = "0 1 0 0"
        slots = [empty, empty, empty, "abc 1 32 25", empty, "def 80 1 1", empty, empty, empty]
        plan = "media packed hls_packed_media 3 0 12 4 0 0 6 0 -13 0"
        data = [s.split() for s in (
            "heap size workspace 0 abc 32 11 12",
            "heap size workspace 0 def 80 11 13",
            " ".join([plan, *slots, "affix end8 none 0 4 0 0 0 8 3 4 0"]),
            "retained hls_packed_media 0 112",
            "heap release workspace abc 0 32 11 14",
            "heap release workspace def 0 80 11 14", "peak 112 0 112 2 size", "rss 216")]
        layouts = []
        events = heap.replay(data, memory, layouts)
        key = ("test", "packed")
        frames = {0x11: ("main", "test:1"), 0x12: ("media_test_workspace", "test:2"),
                  0x13: ("media_test_workspace", "test:3"), 0x14: ("release", "test:4")}
        report = heap.write(self.out, {key: events}, frames, {key: layouts})
        self.assertEqual((report["hls_snapshots"], report["hls_buffers"]), (1, 2))
        snapshot, = corpus.read(self.out / "hls-storage.csv")
        self.assertEqual([snapshot[n] for n in ("segment_url_bytes", "segment_range_bytes", "other_text_bytes",
                                                "capacity_bytes", "used_bytes", "spare_bytes")],
                         ["12", "6", "7", "112", "105", "7"])
        text, runs = corpus.read(self.out / "hls-buffers.csv")
        self.assertEqual((text["buffer"], text["block"], text["at_peak"], text["spare_bytes"]),
                         ("text", "1", "1", "7"))
        self.assertEqual((runs["buffer"], runs["block"], runs["used_bytes"]), ("segment_runs", "2", "80"))
        packed, = corpus.read(self.out / "hls-url-storage.csv")
        self.assertEqual(report["hls_url_layouts"], 1)
        self.assertEqual([packed[n] for n in ("kind", "mode", "index", "end_bytes", "anchor_bytes", "raw_bytes")],
                         ["segment", "affix", "end8", "3", "4", "1"])
        for i, bad in [(1, "compact"), (2, "wrong"), (3, "-1"), (6, "13"), (9, "0"), (11, "-12"),
                       (25, "ef"), (26, "2"), (27, "31"), (28, "33"), (28, "14"), (36, "0"),
                       (49, "numeric"), (50, "end32"), (51, "hex"), (53, "3"), (57, "7"), (59, "0")]:
            with self.subTest(field=i, bad=bad), self.assertRaisesRegex(ValueError, "media"):
                altered = [r[:] for r in data]
                altered[2][i] = bad
                heap.replay(altered, memory, [])
        for altered in (data[:2] + data[3:], data[:3] + data[2:],
                        data[:2] + [data[3], data[2]] + data[4:]):
            with self.assertRaisesRegex(ValueError, "media"):
                heap.replay(altered, memory, [])
        with self.assertRaisesRegex(ValueError, "media"):
            heap.write(self.out, {key: events}, {**frames, 0x12: ("another", "test:2")}, {key: layouts})

    def test_packed_url_storage_separates_header_index_tokens_and_raw_data(self):
        examples = [
            ("affix cycle base64url 2 36 24 0 8 30 0 0 3", 68, 30, 21),
            ("affix fixed hex 3 36 24 0 19 24 0 0 8", 79, 24, 0),
            ("affix end16 none 0 36 2 0 0 29 6 0 0", 38, 29, 23),
            ("affix end32 none 0 36 3 0 0 39 12 0 0", 39, 39, 27),
            ("numeric fixed none 0 36 18 28 0 0 0 0 0", 82, 0, 0),
            ("reference fixed hex 0 36 18 28 0 48 0 0 16", 82, 48, 0),
            ("token fixed base64url 0 36 18 28 0 45 0 0 15", 82, 45, 0)]
        for sample, header, body, raw in examples:
            row = sample.split()
            with self.subTest(sample=sample):
                result = heap.packed_url(row, "part", 3, header + body, header)
                self.assertEqual(result[-1], raw)
                self.assertEqual(sum(result[7:]), header + body)
                for bad in [row[:-1], [*row, "0"], ["unknown", *row[1:]], [*row[:-1], "22"]]:
                    with self.assertRaisesRegex(ValueError, "media"):
                        heap.packed_url(bad, "part", 3, header + body, header)

    def test_url_layouts_match_counted_modes_and_token_writes_once_per_shared_workload(self):
        columns = "fixture storage phase kind mode rows alphabet token_bytes"
        data = [["a", "ordinary", "read", "segment", "affix", 3, "base64url", 9],
                ["a", "packed", "read", "segment", "affix", 3, "base64url", 9],
                ["b", "packed", "seed", "part", "numeric", 4, "none", 0]]
        corpus.save(self.out / "hls-live-rows.csv",
                    "fixture storage phase kind affix recipe numeric_url token reference", [
                        ("a", "ordinary", "read", "segment", 3, 0, 0, 0, 0),
                        ("b", "packed", "seed", "part", 0, 3, 1, 0, 0)])
        corpus.save(self.out / "hls-url-tokens.csv", "fixture storage phase alphabet action accepted stored_bytes", [
            ("a", "ordinary", "read", "base64url", "probe", 2, 0),
            ("a", "ordinary", "read", "base64url", "write", 3, 9)])
        corpus.save(self.out / "hls-url-storage.csv", columns, data)
        heap.check_packed_urls(self.out, {"b"})
        for i, bad in [(0, "b"), (2, "wrong"), (3, "part"), (4, "token"), (5, 2), (6, "hex"), (7, 12)]:
            with self.subTest(field=i, bad=bad), self.assertRaisesRegex(ValueError, "packed URL"):
                altered = [r[:] for r in data]
                altered[1][i] = bad
                corpus.save(self.out / "hls-url-storage.csv", columns, altered)
                heap.check_packed_urls(self.out, {"b"})
        for bad in (data[1:], data[:1] + data[2:], data + data[1:2]):
            with self.assertRaisesRegex(ValueError, "packed URL"):
                corpus.save(self.out / "hls-url-storage.csv", columns, bad)
                heap.check_packed_urls(self.out, {"b"})

    def test_media_layout_matches_each_counted_phase_and_both_shared_snapshots(self):
        counts = "fixture storage phase kind accepted ordinary duration range"
        fields = ("fixture storage phase segments parts segment_url_bytes part_url_bytes "
                  "segment_range_bytes segment_duration_bytes part_duration_bytes")
        seed = ["a", "ordinary", "seed", 3, 0, 120, 0, 0, 24, 0]
        update = ["a", "ordinary", "update", 0, 1, 0, 0, 0, 0, 0]
        rows = [seed, update, ["a", "packed", *seed[2:]], ["a", "packed", *update[2:]]]
        corpus.save(self.out / "hls-live-rows.csv", counts, [
            ("a", "ordinary", "seed", "segment", 1, 0, 1, 0),
            ("a", "ordinary", "seed", "segment", 2, 0, 2, 0),
            ("a", "ordinary", "update", "part", 1, 1, 0, 0)])
        corpus.save(self.out / "hls-storage.csv", fields, rows)
        heap.check_media_rows(self.out, set())
        with self.assertRaisesRegex(ValueError, "counted rows"):
            heap.check_media_rows(self.out, {"a"})
        for i, bad in [(2, "update"), (3, 2), (5, 0), (7, 5), (8, 0)]:
            altered = [r[:] for r in rows]
            altered[2][i] = bad
            corpus.save(self.out / "hls-storage.csv", fields, altered)
            with self.assertRaisesRegex(ValueError, "counted rows"):
                heap.check_media_rows(self.out, set())

    def test_heap_peak_and_retained_blocks_follow_moving_resizes_and_address_reuse(self):
        memory = dict(workload="read", source=8, workspace=10, peak=26, source_peak=10,
                      workspace_peak=16, growth_calls=6, peak_phase="parse", rss=900)
        data = [s.split() for s in (
            "heap input source 0 abc 10 101 102",
            "heap setup workspace 0 def 3 101 202 203",
            "heap parse workspace def 100 16 101 202 203",
            "heap parse source abc abc 8 101 external 402",
            "heap parse workspace 100 100 6 101 202 203",
            "heap copy workspace 0 def 4 101 302",
            "retained read 8 10",
            "heap release workspace def 0 4 101 302",
            "heap release workspace 100 0 6 101 202",
            "heap release source abc 0 8 101 102",
            "peak 26 10 16 6 parse",
            "rss 999")]
        events = heap.replay(data, memory)
        self.assertEqual([r["block"] for r in events], [1, 2, 2, 1, 2, 3, 3, 2, 1])
        self.assertEqual([r["at_peak"] for r in events], [1, 0, 1, 0, 0, 0, 0, 0, 0])
        self.assertEqual([r["retained"] for r in events], [0, 0, 0, 1, 1, 1, 0, 0, 0])
        self.assertEqual([r["previous_bytes"] for r in events], [0, 0, 3, 10, 16, 0, 4, 6, 8])
        self.assertEqual(events[2]["workspace"], 16)
        self.assertEqual(events[4]["operation"], "resize")
        self.assertEqual(events[8]["bytes"], 0)
        self.assertEqual(events[3]["stack"], (0x101, None, 0x402))
        for i in range(len(data)):
            with self.subTest(missing=i), self.assertRaises(ValueError):
                heap.replay(data[:i] + data[i+1:], memory)
        for i, j, value in [(0, 4, "0"), (0, 5, "-10"), (0, 6, "0"), (1, 4, "abc"), (2, 2, "source"),
                            (2, 3, "ee"), (2, 4, "abc"), (2, 6, "unknown"), (3, 7, "0"), (4, 2, "temp"),
                            (5, 1, ""), (6, 2, "7"), (6, 1, "other"), (7, 5, "6"), (10, 1, "27"), (11, 1, "0")]:
            wrong = [r[:] for r in data]
            wrong[i][j] = value
            with self.subTest(row=i, field=j), self.assertRaises(ValueError):
                heap.replay(wrong, memory)
        for key in memory.keys() - {"rss"}:
            with self.subTest(changed=key), self.assertRaises(ValueError):
                heap.replay(data, dict(memory, **{key: 123}))
        with self.assertRaises(ValueError):
            heap.replay(data[:6] + [data[6]] + data[6:], memory)

    def test_heap_trace_preserves_the_first_peak_and_distinct_call_sites(self):
        memory = dict(workload="read", source=2, workspace=4, peak=6, source_peak=2,
                      workspace_peak=4, growth_calls=3, peak_phase="first", rss=900)
        data = [s.split() for s in (
            "heap input source 0 1 2 10 12",
            "heap first workspace 0 2 4 10 13 14",
            "heap free workspace 2 0 4 10 17",
            "heap second workspace 0 2 4 10 15 14",
            "retained read 2 4",
            "heap free workspace 2 0 4 10 17",
            "heap free source 1 0 2 10 17",
            "peak 6 2 4 3 first", "rss 900")]
        events = heap.replay(data, memory)
        frames = {0x10: ("main", "d.c:1"), 0x12: ("read_file", "d.c:2"), 0x13: ("size", "d.c:3"),
                  0x14: ("array_malloc", "d.c:4"), 0x15: ("size", "d.c:5"), 0x17: ("release", "d.c:7")}
        report = heap.write(self.out, {("a", "ordinary"): events}, frames)
        self.assertEqual((report["heap_profiles"], report["heap_events"]), (1, 6))
        rows = corpus.read(self.out / "heap-events.csv")
        self.assertEqual([r["site"] for r in rows if r["at_peak"] == "1"], ["d.c:2", "d.c:3"])
        self.assertEqual([r["site"] for r in rows if r["retained"] == "1"], ["d.c:2", "d.c:5"])
        self.assertEqual(rows[1]["path"], "main > size > array_malloc")
        self.assertEqual(rows[1]["owner"], "size")
        self.assertFalse(any("address" in k for k in rows[0]))
        sites = corpus.read(self.out / "heap-sites.csv")
        self.assertEqual(len(sites), 3)
        self.assertEqual(sum(int(r["peak_bytes"]) for r in sites), 6)
        self.assertEqual(sum(int(r["retained_bytes"]) for r in sites), 6)
        with self.assertRaises(ValueError):
            heap.write(self.out, {("a", "ordinary"): events}, {**frames, 0x13: ("size", "")})

    def test_url_boundaries_and_empty_urls(self):
        p = self.out / "urls.bin"
        def record(data):
            return struct.pack("=i", len(data)) + data
        header = struct.pack("=i", -1) + record(b"a.m3u8")
        p.write_bytes(header + record(b"") + record(b"abc"))
        self.assertEqual(corpus.url_records(p, ["a.m3u8"]), [["a.m3u8", 2, 3]])
        for malformed in [header[:-1], header + b"x", header + record(b"xyz")[:-1],
                          record(b"x"), header + header]:
            p.write_bytes(malformed)
            with self.assertRaises(ValueError):
                corpus.url_records(p, ["a.m3u8"])

    def test_library_capture_survives_relink_and_detects_changes(self):
        source = self.out / "live.so"
        source.write_bytes(b"one")
        library, expected = corpus.capture_library(source, self.out, "a")
        source.unlink()
        self.assertEqual(library.read_bytes(), b"one")
        source.write_bytes(b"two")
        with self.assertRaisesRegex(ValueError, "artifact changed"):
            corpus.verify_inputs({}, {source: expected, library: expected})
        with patch.object(corpus.shutil, "copyfile", side_effect=lambda src, dst: dst.write_bytes(b"partial")):
            with self.assertRaisesRegex(ValueError, "while copying"):
                corpus.capture_library(source, self.out, "b")

    def test_layout_uses_all_symbols_to_place_local_functions(self):
        addresses = {("local", 12): [200, 400], ("other", 2): [212]}
        names = [(0, "local", 12), (12, "other", 2)]
        self.assertEqual(layout.placement(names, addresses), 200)
        for invalid in ([], names[:1], [(1, "local", 12), names[1]]):
            with self.assertRaises(ValueError):
                layout.placement(invalid, addresses)
        a = (12, b"abc")
        for b, same, expected in [(a, True, "identical"), (a, False, "different_object"),
                                  ((13, b"abc"), True, "moved"), ((12, b"bcd"), True, "relinked"),
                                  (None, False, "removed")]:
            self.assertEqual(layout.classify(a, b, same), expected)
        self.assertEqual(layout.classify(None, a, False), "added")

    def test_layout_matches_relocations_and_rejects_unrelated_bytes(self):
        mov = b"\x48\x8b\x05" + bytes(4)
        lea = b"\x48\x8d\x05" + b"\x01\x02\x03\x04"
        got = [(3, "R_X86_64_REX_GOTPCRELX")]
        layout.verify_text(mov, lea, got)
        for kind in ("R_X86_64_PC32", "R_X86_64_PLT32"):
            layout.verify_text(mov, mov[:3] + lea[3:], [(3, kind)])
        for other, slots in [(lea, []), (lea, [(3, "R_X86_64_PC32")]), (lea[:-1], got),
                             (lea, [(4, got[0][1])]), (lea, [(3, "unknown")]), (b"x" + lea[1:], got)]:
            with self.assertRaises(ValueError):
                layout.verify_text(mov, other, slots)

    def test_layout_matches_function_bytes_within_changed_units(self):
        image = b"abc" + bytes(4)
        kind = "R_X86_64_PC32"
        template = layout.function_template(image, [(3, kind)], 0, 7)
        self.assertEqual(template, layout.function_template(b"1234" + image + bytes(4),
                                                           [(0, kind), (7, kind), (11, kind)], 4, 7))
        for offset, size, slots in ((-1, 1, []), (1, 0, []), (3, 5, []), (0, 6, [(3, kind)]),
                                    (4, 3, [(3, kind)]), (0, 7, [(2, kind), (3, kind)])):
            with self.assertRaises(ValueError):
                layout.function_template(image, slots, offset, size)
        a = (10, image)
        relocated = image[:-1] + b"x"
        other = layout.function_template(image, [(3, "R_X86_64_PLT32")], 0, 7)
        for b, right, expected in ((a, other, "same"), ((11, image), other, "moved"),
                                   ((10, relocated), template, "relocated"),
                                   ((11, relocated), template, "moved_relocated"),
                                   ((11, relocated), other, "changed"), (None, None, "removed")):
            self.assertEqual(layout.code_change(a, b, template, right), expected)
        self.assertEqual(layout.code_change(None, a, None, template), "added")
        for before, after in ((None, template), (template, None)):
            with self.assertRaises(ValueError):
                layout.code_change(a, a, before, after)

    def test_layout_tracks_the_owner_of_each_observation_once(self):
        fields = ("record fixture storage workload boundary phase owner_module evidence owner_pc owner "
                  "path context_site samples estimated_ns")
        def capture(owner="scan", pc="0x1f", n=4):
            corpus.save(self.out / "timing.csv", "fixture storage workload boundary samples",
                        [("a", "ordinary", "work", "snapshot", 7)])
            corpus.save(self.out / "owners.csv", fields,
                        [(1, "a", "ordinary", "work", "snapshot", "read", "lib", "transfer_call",
                          pc, owner, "scan", "scan.c:20", n, 67),
                         (2, "a", "ordinary", "work", "snapshot", "read", "driver", "driver_call",
                          "0x10", "scan", "scan", "test.c:31", 3, 32)])
            key = "scan.c.o", "scan"
            return layout.observations(self.out, self.out, "lib", {key: (16, bytes(16))},
                                       {key: "different_object"}, "snapshot", {key: "moved"})
        units, code, contexts = capture()
        self.assertEqual(contexts, {("a", "ordinary", "work"): {("moved", "other", ""): 4,
                                                                 ("other", "other", ""): 3}})
        self.assertEqual(units, {("a", "ordinary", "work"): {"different_object": 4, "other": 3}})
        self.assertEqual(code, {("a", "ordinary", "work"): {"moved": 4, "other": 3}})
        self.assertEqual([(r["category"], r["code"]) for r in corpus.read(self.out / "layout-owners.csv")],
                         [("different_object", "moved"), ("other", "other")])
        for invalid in (dict(owner="other"), dict(pc="0xf"), dict(pc="0x20"), dict(n=5)):
            with self.assertRaises(ValueError):
                capture(**invalid)

    def test_layout_verifies_the_call_in_the_profiled_library(self):
        # The return PC sits just outside the caller. A negative displacement
        # reaches the local "scan" in a different translation unit.
        key = "a.o", "scan"
        parent = "b.o", "read"
        entries = {key: (16, b"aa"), ("b.o", "scan"): (20, b"a"),
                   parent: (32, b"\x90\xe8\xea\xff\xff\xff")}
        changes = {key: "moved", parent: "changed"}
        owner = dict(record="3", owner="scan", owner_pc="11", samples="4", estimated_ns="27",
                     fixture="a", storage="ordinary", boundary="snapshot", phase="read")
        call = dict(owner, address="0x11", return_pc="26", status="direct", call_pc="0x21",
                    caller_object="b.o", caller="read", caller_function="decode", caller_site="b.c:6",
                    compatible_path="read > scan")
        def verify(**edit):
            return layout.caller_context(owner, key, dict(call, **edit), entries, changes)
        self.assertEqual(verify(), ("direct", "changed", "b.o", "read", "decode", "b.c:6",
                                    "0x21", "26", "read > scan"))
        for bad in (dict(address="0x10"), dict(phase="init"), dict(estimated_ns="29"),
                    dict(caller_object="a.o"), dict(caller="scan"), dict(return_pc="25"),
                    dict(call_pc="0x20", return_pc="25"), dict(call_pc="0x22", return_pc="27"),
                    dict(call_pc="0x1f", return_pc="24"), dict(status="unverified"), dict(status="unknown")):
            with self.assertRaises(ValueError):
                verify(**bad)
        for opcode in (b"\xe9\xea", b"\xe8\xee"):
            entries[parent] = (32, b"\x90" + opcode + b"\xff\xff\xff")
            with self.assertRaises(ValueError):
                verify()

    def test_layout_keeps_unknown_callers_and_enforces_coverage(self):
        key = "a.o", "scan"
        corpus.save(self.out / "timing.csv", "fixture storage workload boundary samples",
                    [("a", "ordinary", "work", "snapshot", 4)])
        corpus.save(self.out / "owners.csv", "record fixture storage workload boundary phase owner_module "
                    "evidence owner_pc owner path context_site samples estimated_ns",
                    [(1, "a", "ordinary", "work", "snapshot", "read", "lib", "instruction",
                      "0x11", "scan", "scan", "a.c:1", 4, 27)])
        def run(expected):
            return layout.observations(self.out, self.out, "lib", {key: (16, b"aa")}, {key: "identical"},
                                       "snapshot", {key: "same"}, expected)[2]["a", "ordinary", "work"]
        self.assertEqual(run(None), {("same", "not_profiled", ""): 4})
        def write(*ids, status="unverified", ret="25"):
            corpus.save(self.out / "parser-callers.csv", "record fixture storage boundary phase address owner "
                        "status return_pc call_pc caller_object caller caller_function caller_site compatible_path "
                        "samples estimated_ns",
                        [(i, "a", "ordinary", "snapshot", "read", "11", "scan", status, ret,
                          "", "", "", "", "", "", 4, 27) for i in ids])
        for status in ("unverified", "no_rule", "no_return"):
            write(1, status=status, ret="25" if status == "unverified" else "0")
            self.assertEqual(run({status: 4}), {("same", status, ""): 4})
            row, = corpus.read(self.out / "layout-callers.csv")
            self.assertEqual((row["caller_status"], row["caller"], row["caller_code"]), (status, "", ""))
        for ids, weight in (((1, 1), 8), ((2,), 4), ((1, 3), 8), ((), 0), ((1,), 1)):
            write(*ids)
            with self.assertRaises(ValueError):
                run({"unverified": weight})
        write(1, ret="0")
        with self.assertRaises(ValueError):
            run({"unverified": 4})

    def test_prepared_work_matches_the_complete_parse_subtree_with_local_ids(self):
        fields = "fixture storage phase operation module pc target address id parent_id count bytes"
        def events(root, child):
            return [("a", "ordinary", "read", "call", "runner", "5", "count", "10", root, 0, 1, 0),
                    ("a", "ordinary", "read", "call", "count", "14", "count", "20", child, root, 3, 0),
                    ("a", "ordinary", "read", "transfer.memcpy", "count", "23", "", "0", 8, child, 4, 17)]
        setup = ("a", "ordinary", "size", "call", "runner", "8", "count", "10", 2, 0, 1, 0)
        corpus.save(self.out / "work-raw.csv", fields, [setup, *events(3, 5)])
        memory = {"ordinary": {"a": {"workload": "read"}}}
        def check(data):
            corpus.save(self.out / "prepared-work-raw.csv", fields, data)
            return work.check_prepared(self.out, memory, set())
        self.assertEqual(check(events(4, 6)[::-1]), {("a", "ordinary"): "read"})
        row, = corpus.read(self.out / "prepared-coverage.csv")
        self.assertEqual((row["calls"], row["operations"], row["transfer_bytes"]), ("4", "4", "17"))
        for rows in [[], events(4, 6)[:2], [setup, *events(4, 6)], 2 * events(4, 6)]:
            with self.assertRaises(ValueError):
                check(rows)
        for idx, field, value in [(0, 0, "b"), (0, 1, "packed"), (0, 2, "size"), (0, 5, "6"), (0, 7, "30"),
                                  (1, 9, 0), (1, 10, 4), (2, 3, "size.small"), (2, 9, 4), (2, 11, 18)]:
            rows = [list(r) for r in events(4, 6)]
            rows[idx][field] = value
            with self.assertRaises(ValueError):
                check(rows)

    def test_counted_paths_use_the_target_object_and_preserve_distinct_callers(self):
        symbol = ("a.o", "scan")
        repeated = ("b.o", "scan")
        entries = {symbol: (16, bytes(4)), repeated: (32, bytes(4))}
        fields = "fixture storage phase operation module pc target address id parent_id count bytes"
        data = [("a", "ordinary", "read", "call", "runner", "5", "count", addr, i, 0, 7, 0)
                for i, addr in enumerate(("10", "20", "10"), 1)]
        corpus.save(self.out / "work-raw.csv", fields, data)
        calls = [("a", "ordinary", "read", "5", "read", "scan", 7, i, 0, "read > scan")
                 for i in range(1, 4)]
        def link(rows):
            corpus.save(self.out / "calls.csv", "fixture storage phase pc owner callee calls id parent_id path", rows)
            return work.counted_paths(self.out, Path("count"), entries)
        paths, inlined = link(calls)
        self.assertEqual(inlined, {})
        a = ("a", "ordinary", "read", *symbol)
        self.assertEqual(len(paths[a]), 2)
        self.assertEqual(len(paths["a", "ordinary", "read", *repeated]), 1)
        for field, value in ((2, "other"), (5, "wrong"), (6, 8), (7, 2), (9, "other > scan")):
            broken = [list(r) for r in calls]
            broken[0][field] = value
            with self.assertRaises(ValueError):
                link(broken)

        corpus.save(self.out / "timing.csv", "fixture storage boundary samples workload",
                    [("a", "ordinary", "snapshot", 4, "read"), ("a", "ordinary", "prepared", 3, "read")])
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary owner_module evidence "
                    "owner_pc owner samples estimated_ns",
                    [(1, "a", "ordinary", "read", "snapshot", "lib", "instruction", "0x12", "scan", 1, 10),
                     (2, "a", "ordinary", "read", "snapshot", "lib", "transfer_call", "0x13", "scan", 2, 20),
                     (3, "a", "ordinary", "read", "snapshot", "lib", "instruction", "0x20", "scan", 1, 10),
                     (4, "a", "ordinary", "read", "prepared", "lib", "instruction", "0x12", "scan", 3, 10)])
        self.assertEqual(work.owner_paths(self.out, Path("lib"), entries, entries, paths, inlined),
                         {"same_path": 3, "single_edge": 1})
        first, second = corpus.read(self.out / "owner-paths.csv")
        self.assertEqual((first["records"], first["call_ids"], first["calls"]), ("1 2", "1 3", "14"))
        self.assertEqual((second["records"], second["call_ids"], second["calls"]), ("3", "2", "7"))
        prepared = {("a", "ordinary"): "read"}
        self.assertEqual(work.owner_paths(self.out, Path("lib"), entries, entries, paths, inlined, prepared),
                         {"same_path": 3})
        prepared_row, = corpus.read(self.out / "prepared-owner-paths.csv")
        self.assertEqual((prepared_row["records"], prepared_row["call_ids"]), ("4", "1 3"))
        self.assertEqual(corpus.read(self.out / "owner-paths.csv"), [first, second])
        for invalid in ({}, {("a", "ordinary"): "setup"}, {**prepared, ("a", "packed"): "read"}):
            with self.assertRaises(ValueError):
                work.owner_paths(self.out, Path("lib"), entries, entries, paths, inlined, invalid)
        corpus.save(self.out / "timing.csv", "fixture storage boundary samples workload",
                    [("a", "ordinary", "snapshot", 4, "read"), ("a", "ordinary", "prepared", 3, "other")])
        with self.assertRaises(ValueError):
            work.owner_paths(self.out, Path("lib"), entries, entries, paths, inlined, prepared)
        calls[0] = (*calls[0][:4], "open", *calls[0][5:-1], "open > scan")
        work.owner_paths(self.out, Path("lib"), entries, entries, *link(calls))
        first, _ = corpus.read(self.out / "owner-paths.csv")
        self.assertEqual((first["status"], first["paths"], first["counted_path"]), ("multiple_paths", "2", ""))
        self.assertEqual(work.owner_paths(self.out, Path("lib"), entries, {symbol: entries[symbol]}, {}, {}),
                         {"no_counted_symbol": 1, "no_counted_call": 3})

    def test_inlined_callers_explain_paths_without_inventing_call_counts(self):
        release = {("a.o", "scan"): (64, bytes(4))}
        counted = {("a.o", "outer"): (16, bytes(4)), ("b.o", "decode"): (32, bytes(4))}
        prefix = ("a", "ordinary", "read")
        corpus.save(self.out / "work-raw.csv", "fixture storage phase operation module pc target address id "
                    "parent_id count bytes", [(*prefix, "call", "runner", "5", "count", "10", 1, 0, 1, 0),
                                              (*prefix, "call", "count", "12", "count", "20", 2, 1, 10, 0)])
        corpus.save(self.out / "calls.csv", "fixture storage phase pc owner function callee calls id parent_id path",
                    [(*prefix, "5", "read", "read", "outer", 1, 1, 0, "read > outer"),
                     (*prefix, "12", "outer", "inner", "decode", 10, 2, 1, "read > outer > decode")])
        corpus.save(self.out / "timing.csv", "fixture storage boundary samples", [("a", "ordinary", "snapshot", 2)])
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary owner_module evidence "
                    "owner_pc owner samples estimated_ns", [(1, *prefix, "snapshot", "lib", "instruction",
                                                            "0x40", "scan", 2, 33)])
        def link(frames):
            with patch.object(work, "lookup", return_value={18: frames}):
                return work.counted_paths(self.out, Path("count"), counted)
        stack = [("inner", "x:2"), ("scan", "x:3"), ("outer", "x:4")]
        direct, inline = link(stack)
        self.assertEqual(work.owner_paths(self.out, Path("lib"), release, counted, direct, inline), {"inline_path": 2})
        row, = corpus.read(self.out / "owner-paths.csv")
        self.assertEqual((row["counted_path"], row["inline_call_ids"], row["call_ids"], row["calls"]),
                         ("read > outer > scan", "2", "", ""))
        with self.assertRaises(ValueError):
            link(stack[:-1])
        with self.assertRaises(ValueError):
            link(stack[1:])
        key = (*prefix, "a.o", "scan")
        inline[key].append((("other", (("a.o", "scan"),)), "3"))
        self.assertEqual(work.owner_paths(self.out, Path("lib"), release, counted, direct, inline),
                         {"multiple_inline_paths": 2})
        self.assertEqual(corpus.read(self.out / "owner-paths.csv")[0]["counted_path"], "")

    def test_frame_rules_require_matching_code_and_explicit_return_location(self):
        symbol = {16: ("fn", b"0123456789")}
        listing = ("00000018 0000005c 00000000 FDE cie=00000000 pc=00000010...0000001a\n"
                   "  0x10: CFA=RSP+8: RIP=[CFA-8]\n"
                   "  0x12: CFA=RSP+16: RBP=[CFA-16], RIP=[CFA-8]\n"
                   "  0x14: CFA=RBP+8: RIP=[CFA-8]\n"
                   "  0x16: CFA=RSP+12: RIP=[CFA-8]\n"
                   "  0x18: CFA=RSP+24: RIP=[CFA-16]\n")
        self.assertEqual(callers.frame_intervals(listing, symbol, symbol),
                         [(16, 18, 0, 16, "fn"), (18, 20, 8, 16, "fn")])
        for bad in (listing * 2, listing.replace("0x14:", "0x11:"), listing.replace("0x18:", "0x1b:"),
                    listing.replace("0000001a", "0000001b"), listing.replace("0x10:", "0x11:"),
                    listing.replace("RIP=[CFA-8]", "RIP=[CFA-16], RIP=[CFA-8]")):
            with self.assertRaises(ValueError):
                callers.frame_intervals(bad, symbol, symbol)
        for other in ({}, {16: ("other", b"0123456789")}, {16: ("fn", b"012345678x")}):
            with self.assertRaises(ValueError):
                callers.frame_intervals(listing, symbol, other)

    def test_parser_returns_require_exact_call_bytes_and_destination(self):
        key = ("one.c.o", "scan")
        function = (32, bytes.fromhex("e8 eb ff ff ff c3"))
        listing = "    20: e8 eb ff ff ff     callq 0x10 <helper>\n"
        def find(text, body=function):
            return callers.return_calls(text, {key: body}, {37})
        self.assertEqual(find(listing), {37: (32, key, 16)})
        self.assertFalse(callers.return_calls(listing, {key: function}, {36}))
        self.assertFalse(find(listing.replace("callq", "jmpq")))
        for bad in (listing * 2, listing.replace("0x10", "0x11"), listing.replace("e8 eb", "e8 ec")):
            with self.assertRaises(ValueError):
                find(bad)
        with self.assertRaises(ValueError):
            find(listing, (32, function[1][:4]))

    def test_parser_indirect_calls_need_an_exact_instruction_boundary(self):
        key = ("one.c.o", "scan")
        code = {key: (32, bytes.fromhex("41 ff d6 c3"))}
        listing = "  20: 41 ff d6   callq *%r14\n"
        self.assertEqual(callers.return_calls(listing, code, {34, 35, 36}), {35: (32, key, None)})
        self.assertFalse(callers.return_calls(listing.replace("callq", "jmpq"), code, {35}))
        for bad in (listing * 2, listing.replace("d6", "d7"), listing.replace("*%r14", "0x19")):
            with self.assertRaises(ValueError):
                callers.return_calls(bad, code, {35})

    def test_parser_plt_requires_the_stub_jump_slot_and_matching_local_symbol(self):
        listing = ("0000000000000020 <scan@plt>:\n"
                   "   20: ff 25 0a 00 00 00    jmpq *0xa(%rip)  # 0x30 <got>\n")
        slots = "000030  000107  R_X86_64_JUMP_SLOT  000010 scan + 0\n"
        def find(text=listing, table=slots):
            return callers.plt_targets(text, table, {16: "scan"})
        self.assertEqual(find(), {32: 16})
        for bad in ("", slots.replace("scan", "read"), slots.replace("000010", "000000"),
                    slots.replace("JUMP_SLOT", "GLOB_DAT"), slots.replace("+ 0", "+ 1")):
            self.assertFalse(find(table=bad))
        self.assertFalse(find(listing.replace("scan", "bar")))
        for bad in (listing * 2, listing.replace("0a 00", "0b 00"), listing.replace("20:", "21:")):
            with self.assertRaises(ValueError):
                find(bad)
        with self.assertRaises(ValueError):
            find(table=slots * 2)

    def test_unverified_return_sites_keep_the_referenced_symbol_separate(self):
        symbols = {16: ("source", "read", "0x10", [("parse", "a.c:1")])}
        def describe(dest, name="read"):
            return callers.describe_return((16, ("a.o", name), dest), 32, {32: "match", 64: "other"},
                                           {8: 32, 12: 64}, symbols)
        self.assertEqual(describe(8), ("plt_match", "0x10", "a.o", "read", "parse", "a.c:1", "0x8", "match"))
        for dest, kind, name in [(12, "plt_other", "other"), (None, "indirect", ""),
                                 (64, "other_entry", "other"), (18, "unknown_target", "")]:
            details = describe(dest)
            self.assertEqual((details[0], details[-1]), (kind, name))
        with self.assertRaises(ValueError):
            describe(8, "wrong_name")

    def test_retention_reconciles_refill_batches_events_text_and_child_calls(self):
        reader = work.HLS_RETENTION_READER
        scope = ("a", "packed", "seed")
        owner = "measure_seekable_storage"
        path = f"driver > {owner} > {reader}"
        child = "hls_read_snapshot_with_decimal"
        # One batch stays in the window, one retains text and one fails
        # on its second event with a final event still unvisited.
        events = dict(measure=(3, 11), direct=(1, 2), inspect=(2, 9), visit=(10, 121),
                      bypass=(1, 9), part=(1, 18), ignored=(1, 7), declaration=(2, 20), type=(1, 12),
                      uri=(2, 49), longest=(1, 25), **{"pass": (2, 6)}, copied=(1, 12), reused=(1, 9),
                      failed=(1, 11), unvisited=(1, 1), window=(1, 2), retained=(1, 6))

        def run(values, n=3, parent=1, caller=owner, children=3, child_parent=1):
            edges = [(*scope, reader, n, path, 1, owner, owner, 0)]
            if children:
                edges.append((*scope, child, children, path + " > " + child, 2, reader, reader, child_parent))
            corpus.save(self.out / "calls.csv", "fixture storage phase callee calls path id owner function parent_id",
                        edges)
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes path "
                        "parent_id", [(*scope, reader, reader, caller, "retain." + op, count, size, path, parent)
                                      for op, (count, size) in values.items()])
            return work.summarize(self.out)

        summary = run(events)
        self.assertEqual((summary["hls_retention_batches"], summary["hls_retention_events"]), (3, 10))
        row, = corpus.read(self.out / "hls-retention.csv")
        self.assertEqual([row[k] for k in ("call_id", "owner", "offered", "visited", "unvisited", "input_bytes",
                                           "copied_bytes", "reused_bytes", "failed", "path")],
                         ["1", owner, "11", "10", "1", "121", "12", "9", "1", path])
        for bad in (dict(parent=2), dict(caller="other"), dict(n=4), dict(children=0), dict(child_parent=2)):
            with self.assertRaises(ValueError):
                run(events, **bad)
        for tag in events.keys() - {"longest"}:
            with self.assertRaises(ValueError, msg=tag):
                run({k: v for k, v in events.items() if k != tag})
        for edit in (dict(visit=(10, 120)), dict(longest=(1, 60)), dict(unknown=(1, 0)),
                     dict(copied=(1, 11)), dict(unvisited=(1, 0)), dict(retained=(1, 8))):
            with self.assertRaises(ValueError):
                run({**events, **edit})
        empty = dict(measure=(1, 0), inspect=(1, 0), window=(1, 0))
        self.assertEqual(run(empty, n=1, children=0)["hls_retention_events"], 0)
        with self.assertRaises(ValueError):
            run(dict(read=(1, 0), inspect=(1, 0), window=(1, 0)), n=1, children=0)

    def test_retention_costs_separate_sizing_from_playback(self):
        key = ("a", "ordinary", "seed")
        reader = work.HLS_RETENTION_READER
        fields = work.HLS_RETENTION_FIELDS
        corpus.save(self.out / "hls-retention.csv", "fixture storage phase owner " + " ".join(fields),
                    [(*key, owner, n, *([0] * (len(fields) - 1)))
                     for owner, n in [("read_media", 4), ("measure_seekable_storage", 9)]])
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary evidence path samples estimated_ns "
                    "owner_pc", [(1, *key, "snapshot", "instruction", "read_media > " + reader, 3, 12, "0x11"),
                                 (2, *key, "snapshot", "instruction", reader, 1, 2, "0x22"),
                                 (3, *key, "snapshot", "instruction", reader, 2, 7, "0x33")])
        corpus.save(self.out / "parser-callers.csv", "record fixture storage phase boundary owner status address "
                    "samples caller_function caller",
                    [(2, *key, "snapshot", reader, "direct", "22", 1, "measure_seekable_storage",
                      "measure_seekable_storage")])
        self.assertEqual(work.hls_retention_costs(self.out, {key[:2]: "parse"}), dict(matched=4, no_caller=2))
        matched = {r["owner"]: (r["calls"], r["records"])
                   for r in corpus.read(self.out / "hls-retention-costs.csv") if r["status"] == "matched"}
        self.assertEqual(matched, {"read_media": ("4", "1"), "measure_seekable_storage": ("9", "2")})

    def test_geometry_reconciles_every_attempt_and_metadata_skip(self):
        reader = work.HLS_GEOMETRY_READER
        scope = ("a", "packed", "sizing")
        sizing = "driver > measure_run"
        path = sizing + " > " + reader
        edges = [(*scope, "measure_run", 5, sizing, 1, "driver", "measure_segment_run", 0),
                 (*scope, reader, 3, path, 2, "measure_run", "hls_compact_extend_shape", 1)]
        metadata = [("compact.measure", 5), ("compact.first", 1), ("compact.segment", 4),
                    ("compact.same_segment", 4), ("sizing.segment", 5), ("sizing.first", 1),
                    ("sizing.ranged", 2), ("sizing.stable", 1), ("sizing.variable", 1)]
        events = [("simple_segment", 1), ("same", 1), ("ranged_segment", 2), ("extend", 1), ("range", 1)]

        def summarize(values, calls=edges, parent=2, skip=1, size=0):
            corpus.save(self.out / "calls.csv", "fixture storage phase callee calls path id owner function parent_id",
                        calls)
            rows = [(*scope, "measure_run", "measure_run", "driver", op, n, 0, sizing, 1) for op, n in metadata]
            if skip:
                rows.append((*scope, "measure_run", "measure_variable_duration", "measure_run", "geometry.skipped",
                             skip, 0, sizing, 1))
            rows.extend((*scope, reader, reader, "hls_compact_extend_shape", "geometry." + op, n, size, path, parent)
                        for op, n in values)
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes path "
                        "parent_id", rows)
            return work.summarize(self.out)

        summary = summarize(events)
        self.assertEqual((summary["geometry_checks"], summary["geometry_rejections"]), (3, 1))
        row, = corpus.read(self.out / "hls-geometry.csv")
        self.assertEqual([row[k] for k in ("call_id", "owner", "calls", "rejected", "path")],
                         ["2", "measure_run", "3", "1", path])
        total, = corpus.read(self.out / "hls-geometry-totals.csv")
        self.assertEqual([total[k] for k in ("same_segment", "skipped", "calls", "rejected")], ["4", "1", "3", "1"])
        for i in range(len(events)):
            with self.assertRaises(ValueError):
                summarize(events[:i] + events[i+1:])
        for changes in (dict(parent=3), dict(size=1), dict(skip=0), dict(calls=edges[:1]),
                        dict(calls=edges + edges[1:]), dict(calls=[edges[0], (*edges[1][:-1], 3)])):
            with self.assertRaises(ValueError):
                summarize(events, **changes)
        for tag in ("division", "period", "unknown", "bad_step", "repeat"):
            with self.assertRaises(ValueError):
                summarize([*events, (tag, 1)])

    def test_geometry_costs_keep_sizing_separate_from_writing_in_one_phase(self):
        key = ("a", "ordinary", "read")
        reader = work.HLS_GEOMETRY_READER
        fields = work.HLS_GEOMETRY_FIELDS
        append = "hls_compact_append"
        shape = "hls_compact_extend_shape"
        corpus.save(self.out / "hls-geometry.csv", "fixture storage phase owner caller " + " ".join(fields),
                    [(*key, owner, shape, n, *([0] * (len(fields) - 1)))
                     for owner, n in [(append, 3), ("measure_run", 2)]])
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary evidence path samples estimated_ns "
                    "owner_pc", [(1, *key, "snapshot", "instruction", f"{append} > {shape} > {reader}", 4, 12, "0x11"),
                                 (2, *key, "snapshot", "instruction", reader, 1, 2, "0x22"),
                                 (3, *key, "prepared", "instruction", reader, 2, 7, "0x33")])
        corpus.save(self.out / "parser-callers.csv", "record fixture storage phase boundary owner status address "
                    "samples caller_function caller",
                    [(2, *key, "snapshot", reader, "direct", "22", 1, shape, "measure_run")])
        self.assertEqual(work.hls_geometry_costs(self.out, {key[:2]: "read"}),
                         dict(matched=5, no_caller=2, unsampled_groups=2))
        matched = {r["owner"]: (r["calls"], r["records"])
                   for r in corpus.read(self.out / "hls-geometry-costs.csv") if r["status"] == "matched"}
        self.assertEqual(matched, {append: ("3", "1"), "measure_run": ("2", "2")})

    def test_compact_row_counts_must_explain_each_call_and_field(self):
        prefix = ("a", "packed", "read")
        measure = (*prefix, "measure_run")
        append = (*prefix, "hls_compact_append")
        corpus.save(self.out / "calls.csv", "fixture storage phase callee calls path id owner function",
                    [(*measure, 5, "driver > measure_run", 1, "driver", "measure_segment_run"),
                     (*measure, 4, "driver > measure_run", 2, "driver", "measure_part_run"),
                     (*append, 12, "driver > append_compact_row > hls_compact_append", 3, "driver", "append_compact_row")])
        from collections import Counter
        one = Counter(measure=9, first=1, range=2, segment=4, part=2, same_part=2,
                      same_segment=1, flags=1, key=1, bitrate=1)
        two = Counter(append=12, first=1, duration=2, segment=9, same_segment=6, map=1, discontinuity=1, date=1)
        def verify(a=one, b=two):
            return work.compact_metadata(self.out, {measure: a, append: b}, work.work_calls(self.out)["compact"])
        self.assertEqual(verify(), dict(compact_rows=21, metadata_checks=15, metadata_equal=9))
        with self.assertRaises(ValueError):
            work.compact_metadata(self.out, {append: two}, work.work_calls(self.out)["compact"])
        for invalid in [dict(first=0), dict(measure=10), dict(part=1, segment=5), dict(same_part=1),
                        dict(duration=1, range=1), dict(extra=1), dict(part=5, segment=1, same_part=2)]:
            with self.assertRaises(ValueError):
                verify(Counter({**one, **invalid}))
        with self.assertRaises(ValueError):
            verify(b=Counter({**two, "duration": 1, "range": 1}))

    def test_compact_work_requires_one_accountable_call_chain(self):
        reader = work.HLS_GEOMETRY_READER
        check = "driver > measure_run > " + reader
        corpus.save(self.out / "calls.csv", "fixture storage phase callee calls path id owner function parent_id",
                    [("a", "packed", "read", "measure_run", 2, "driver > measure_run", 1, "driver", "measure_part_run", 0),
                     ("a", "packed", "read", reader, 1, check, 2, "measure_run", "hls_compact_extend_shape", 1)])
        def report(path, size=0):
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes path parent_id",
                        [("a", "packed", "read", "helper", "fn", "outer", "compact." + op, count, size, path, 1)
                         for op, count in (("measure", 2), ("first", 1), ("part", 1), ("same_part", 1))]
                        + [("a", "packed", "read", "measure_run", "measure_run", "outer", "sizing.part", 2, 8,
                            "driver > measure_run", 1)]
                        + [("a", "packed", "read", reader, reader, "hls_compact_extend_shape", "geometry." + op,
                            1, 0, check, 2) for op in ("simple_part", "same")])
            return work.summarize(self.out)
        path = "driver > measure_run > helper"
        self.assertEqual(report(path)["metadata_equal"], 1)
        for name, size in [(path, 4), ("driver > helper", 0), (path + " > hls_compact_append", 0)]:
            with self.assertRaises(ValueError):
                report(name, size)

    def test_sizing_links_each_segment_and_part_to_its_call_site(self):
        prefix = ("a", "packed", "sizing")
        path = "driver > measure_run"
        key, other = (*prefix, "4", path), (*prefix, "8", path)
        parents = {key: ("driver", "measure_segment_run", 5), other: ("driver", "measure_part_run", 2)}
        counts = {(*prefix, "measure_run"): Counter(measure=7, first=2, segment=4, part=1, same_segment=3)}
        segments = Counter(segment=5, segment_bytes=43, first=1, first_bytes=7, stable=3, stable_bytes=31,
                           metadata=1, metadata_bytes=5)
        parts = Counter(part=2, part_bytes=8)
        def verify(a=segments, b=parts, calls=parents):
            return work.hls_run_sizing(self.out, {key: a, other: b}, calls, counts)
        self.assertEqual(verify(), dict(sized_segments=5, sized_parts=2, stable_segments=3))
        rows = corpus.read(self.out / "hls-run-sizing.csv")
        self.assertEqual([(r["call_id"], r["function"], r["stable"], r["stable_bytes"]) for r in rows],
                         [("4", "measure_segment_run", "3", "31"), ("8", "measure_part_run", "0", "0")])
        for error in (dict(stable=2), dict(stable_bytes=29), dict(extra=1), dict(first=0, metadata=2),
                      dict(metadata=0, stable=4, metadata_bytes=0, stable_bytes=36), dict(implicit_bytes=1)):
            with self.assertRaises(ValueError):
                verify(Counter({**segments, **error}))
        for wrong in (parts, Counter(segment=2, segment_bytes=8, first=2, first_bytes=8)):
            with self.assertRaises(ValueError):
                verify(wrong, segments)
        with self.assertRaises(ValueError):
            verify(calls={key: parents[key]})
        with self.assertRaises(ValueError):
            verify(calls={**parents, other: ("driver", "measure_segment_run", 2)})

    def test_sizing_rejects_missing_or_misplaced_work(self):
        corpus.save(self.out / "calls.csv", "fixture storage phase callee calls path id owner function",
                    [("a", "ordinary", "run", "measure_run", 1, "driver > measure_run", 3, "driver", "measure_segment_run")])
        for parent, path, tags in [(3, "driver > measure_run", []), (4, "driver > measure_run", ["segment", "first"]),
                                   (3, "driver > helper", ["segment", "first"]), (3, "driver > measure_run", ["part"]),
                                   (3, "other > measure_run", ["segment", "first"])]:
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes path parent_id",
                        [("a", "ordinary", "run", "measure_run", "measure_run", "outer", "compact." + op, 1, 0,
                          "driver > measure_run", 3) for op in ("measure", "first")]
                        + [("a", "ordinary", "run", "measure_run", "measure_run", "outer", "sizing." + op, 1, 3,
                            path, parent) for op in tags])
            with self.assertRaises(ValueError):
                work.summarize(self.out)

    def test_sampled_callers_only_narrow_matching_counted_paths(self):
        one, two, child = ("a.o", "scan"), ("b.o", "scan"), ("c.o", "read")
        path = ("driver", (one, child))
        direct = [(path, {}), (path, {}), (("driver", (two, child)), {})]
        self.assertEqual(callers.compatible_paths(one, direct, []), (2, 1, "driver > scan > read"))
        self.assertEqual(callers.compatible_paths(child, direct, []), (2, 0, ""))
        inline = [(("driver", (two, one, child)), "5")]
        self.assertEqual(callers.compatible_paths(one, direct, inline), (3, 2, ""))
        self.assertEqual(callers.compatible_paths(one, [], inline), (1, 1, "driver > scan > scan > read"))
        self.assertEqual(callers.compatible_paths(one, [(("driver", (child,)), {})], []), (1, 0, ""))

    def test_expanded_caller_paths_need_the_entire_inline_chain_in_the_correct_object(self):
        caller, inner, child = ("a.o", "scan"), ("a.o", "next"), ("b.o", "read")
        frames = [("next", "a.c:4"), ("scan", "a.c:3")]
        prefix = ("a", "ordinary")
        target = (*prefix, "step", *child)
        contexts = {(*prefix, "1"): ("0", ()),
                    (*prefix, "2"): ("1", ((*caller, "a.c:3"),)),
                    (*prefix, "3"): ("2", ((*inner, "a.c:4"),)),
                    (*prefix, "4"): ("2", (("c.o", "next", "a.c:4"),)),
                    (*prefix, "5"): ("2", ((*inner, "a.c:6"),)),
                    (*prefix, "6"): ("1", ((*caller, "a.c:3"), (*inner, "a.c:4"))),
                    (*prefix, "7"): ("2", ((*inner, "a.c:4"), ("a.o", "read", "a.c:9")))}
        choices = [(("driver", (caller, inner, child)), {"id": i}) for i in ("6", "5", "4", "3")]
        def match(stack, group=choices):
            return callers.source_paths(target, caller, stack, group, [], contexts)
        self.assertEqual(match(frames), ("scan > next", 1, "driver > scan > next > read", "3 6"))
        self.assertEqual(match(frames, choices[1:3]), ("scan > next", 0, "", ""))
        inline = [(("driver", (caller, inner, ("a.o", "read"))), "7")]
        self.assertEqual(callers.source_paths((*target[:-2], "a.o", "read"), caller, frames, [], inline, contexts),
                         ("scan > next", 1, "driver > scan > next > read", "7"))
        self.assertEqual(callers.source_paths(target, caller, frames, [], inline, contexts)[1], 0)
        for invalid in (list(reversed(frames)), [("next", ""), frames[-1]], [("", "a.c:4"), frames[-1]]):
            with self.assertRaises(ValueError):
                match(invalid)

    def test_tail_branches_verify_offsets_and_disambiguate_local_symbols(self):
        body = bytes.fromhex("eb 0e 72 0c e9 07 00 00 00 0f 85 01 00 00 00")
        listing = ("  20: eb 0e       jmp 0x30\n  22: 72 0c       jb 0x30\n"
                   "  24: e9 07 00 00 00     jmp 0x30\n  29: 0f 85 01 00 00 00     jne 0x30\n"
                   "  40: eb ee    jmp 0x30\n  42: eb 00    jmp 0x44\n  44: ff e0    jmpq *%rax\n")
        entries = {("a.o", "scan"): (32, body), ("b.o", "scan"): (64, bytes.fromhex("eb ee eb 00 ff e0")),
                   ("a.o", "helper"): (48, b"\xc3")}
        rules = [(32, 36, 32, "scan", 0), (36, 47, 32, "scan", 16), (64, 65, 64, "scan", 0)]
        jumps = callers.entry_jumps(listing, entries, rules)
        self.assertEqual(jumps, {(32, 48): [(32, False, True), (34, True, True), (36, False, False),
                                            (41, True, False)], (64, 48): [(64, False, False)]})
        for bad in (listing.replace("eb 0e", "eb 0f"), listing.replace("0x30", "0x40", 1),
                    listing.replace("jb", "jmp"), listing + listing):
            with self.assertRaises(ValueError):
                callers.entry_jumps(bad, entries, rules)

    def test_tail_branch_needs_a_complete_matching_frame_with_return_at_rsp(self):
        entries = {("a.o", "x"): (32, bytes.fromhex("eb 0e")), ("a.o", "y"): (48, b"\xc3")}
        for frame in ([], [(32, 34, 32, "x", 8)], [(31, 35, 31, "x", 0)], [(32, 34, 32, "y", 0)]):
            jumps = callers.entry_jumps(" 20: eb 0e   jmp  0x30", entries, frame)
            self.assertEqual(jumps[32, 48], [(32, False, False)])

    def test_jump_path_requires_both_edges_in_the_same_objects(self):
        caller, via, other, leaf = ("a.o", "scan"), ("a.o", "wrapper"), ("b.o", "wrapper"), ("b.o", "copy")
        direct = [(("root", (caller, via, leaf)), {"id": "5"}), (("root", (caller, other, leaf)), {"id": "6"})]
        inline = [(("root", (caller, via, leaf)), "7")]
        match = callers.match_paths((caller, via), direct, inline)
        self.assertEqual(match, (2, 1, "root > scan > wrapper > copy", "5 7"))
        self.assertEqual(callers.match_paths((via, caller), direct, inline), (2, 0, "", ""))
        inline.append((("next", (caller, via, leaf)), "10"))
        self.assertEqual(callers.match_paths((caller, via), direct, inline), (3, 2, "", "5 7 10"))

    def test_possible_tail_jump_never_assigns_an_immediate_caller(self):
        helper, via, caller = ("a.o", "copy"), ("b.o", "wrapper"), ("b.o", "scan")
        key = ("a", "ordinary", "read")
        target = {(*key, *helper): [(("driver", (caller, via, helper)), {"id": "5"})]}
        corpus.save(self.out / "addresses.csv", "fixture storage phase boundary module address parent_pc samples",
                    [(*key, mode, "lib", "11", "35", 2) for mode in ("snapshot", "prepared")])
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary owner_module owner_pc owner "
                    "evidence samples estimated_ns",
                    [(i, *key, mode, "lib", "11", "copy", "instruction", 2, 10)
                     for i, mode in enumerate(("snapshot", "prepared"), 1)])
        for code, off, expected in (("", 0, "no_jump"), ("  20: eb ee    jmp 0x10\n", 8, "no_rule"),
                                    ("  20: eb ee    jmp 0x10\n", 0, "single"),
                                    ("  20: eb ee    jmp 0x10\n  22: 72 ec    jb 0x10\n", 0, "multiple")):
            corpus.save(self.out / "frame-rules.csv", "start end return_offset entry owner",
                        [("0x10", "0x14", 8, "0x10", "copy"), ("0x20", "0x24", off, "0x20", "wrapper")])
            listing = code + "  30: e8 eb ff ff ff     callq 0x20\n"
            release = {helper: (16, bytes(4)), via: (32, bytes.fromhex("eb ee 72 ec")),
                       caller: (48, bytes.fromhex("e8 eb ff ff ff"))}
            with patch.object(callers.subprocess, "check_output", return_value=listing), \
                    patch.object(callers, "resolve", return_value=({48: ("source", "scan", "0x30", [])}, None)):
                outcome = callers.caller_report(self.out, Path("lib"), None, release, target, {}, {})
                unlinked = corpus.read(self.out / "parser-jumps.csv")
                linked = callers.caller_report(self.out, Path("lib"), None, release, target, {}, {},
                                               {("a", "ordinary"): "read"})
                checked = corpus.read(self.out / "parser-jumps.csv")
                with self.assertRaises(ValueError):
                    callers.caller_report(self.out, Path("lib"), None, release, target, {}, {},
                                          {("a", "ordinary"): "sizing"})
            self.assertEqual(outcome["entry_jumps"], {expected: 4})
            self.assertEqual(outcome["samples"], {"unverified": 4})
            self.assertEqual(linked["prepared_jump_paths"], outcome["jump_paths"])
            self.assertEqual(checked[0], unlinked[0])
            self.assertEqual(checked[1]["evidence_ids"], checked[0]["evidence_ids"])
            self.assertFalse(any(row["caller"] for row in corpus.read(self.out / "parser-callers.csv")))
            first, prepared = unlinked
            self.assertFalse(prepared["evidence_ids"])
            self.assertEqual(first["evidence_ids"], "5" if first["stack_matches"] else "")

    def test_dynamic_sites_keep_candidate_paths_separate_from_direct_calls(self):
        helper, caller = ("a.o", "copy"), ("b.o", "scan")
        key = ("a", "ordinary", "read")
        target = {(*key, *helper): [(("driver", (caller, helper)), {"id": "5"})]}
        contexts = {("a", "ordinary", "5"): ("0", ((*caller, "b.c:4"),))}
        release = {helper: (16, bytes(4)), caller: (48, bytes.fromhex("ff d0 e8 d1 ff ff ff"))}
        listing = "  30: ff d0   callq *%rax\n  32: e8 d1 ff ff ff    callq 0x8\n"
        resolved = {48: ("source", "scan", "0x30", [("scan", "b.c:4")]),
                    50: ("source", "scan", "0x32", [("scan", "b.c:5")])}
        corpus.save(self.out / "frame-rules.csv", "start end return_offset entry owner",
                    [("0x10", "0x14", 8, "0x10", "copy")])
        corpus.save(self.out / "addresses.csv", "fixture storage phase boundary module address parent_pc samples",
                    [(*key, "snapshot", "lib", "11", "32", 2),
                     (*key, "prepared", "lib", "12", "37", 3)])
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary owner_module owner_pc owner "
                    "evidence samples estimated_ns",
                    [(1, *key, "snapshot", "lib", "11", "copy", "instruction", 2, 10),
                     (2, *key, "prepared", "lib", "12", "copy", "instruction", 3, 15)])
        def capture(stub, prepared):
            with patch.object(callers.subprocess, "check_output", return_value=listing), \
                    patch.object(callers, "plt_targets", return_value={8: stub}), \
                    patch.object(callers, "resolve", return_value=(resolved, None)):
                outcome = callers.caller_report(self.out, Path("lib"), None, release, target, {}, contexts, prepared)
            self.assertEqual(outcome["samples"], {"unverified": 5})
            self.assertFalse(any(row["caller"] or row["compatible_path"]
                                 for row in corpus.read(self.out / "parser-callers.csv")))
            return outcome["site_paths"], corpus.read(self.out / "parser-site-paths.csv")
        both = {("a", "ordinary"): "read"}
        stats, (first, second) = capture(16, both)
        self.assertEqual(stats["snapshot"]["indirect"], {"unique": 2})
        self.assertEqual(stats["prepared"]["plt_match"], {"no_match": 3})
        self.assertEqual(first["source_path"], "driver > scan > copy")
        self.assertEqual(first["source_ids"], "5")
        self.assertEqual(second["compatible_path"], first["compatible_path"])
        self.assertEqual(second["evidence_ids"], "5")
        self.assertEqual(second["source_matches"], "0")
        self.assertFalse(second["source_path"] or second["source_ids"])
        self.assertEqual(capture(48, both)[1], [first])
        self.assertEqual(capture(16, None)[1], [first])
        resolved[48] = ("source", "scan", "0x30", [])
        target[(*key, *helper)][0] = (("driver", (("other.o", "scan"), helper)), {"id": "5"})
        stats, (row,) = capture(48, both)
        self.assertEqual(stats["snapshot"]["indirect"], {"missing_frames": 2})
        self.assertEqual(row["matching_paths"], "0")
        self.assertFalse(row["source_matches"] or row["evidence_ids"])

    def test_parser_caller_report_separates_verified_returns_and_unresolved_samples(self):
        helper, caller, other = ("a.o", "helper"), ("b.o", "scan"), ("c.o", "scan")
        entry = (32, bytes.fromhex("e8 eb ff ff ff c3"))
        release = {helper: (16, bytes(4)), caller: entry}
        key = ("a", "ordinary", "read")
        targets = {(*key, *helper): [(("driver", (site, helper)), {}) for site in (caller, other)]}
        code = "    20: e8 eb ff ff ff     callq 0x10 <helper>\n"
        resolved = {32: ("source", "scan", "0x20", [("inline", "a.c:1"), ("scan", "a.c:2")])}
        corpus.save(self.out / "frame-rules.csv", "start end return_offset entry owner",
                    [("0x10", "0x13", 8, "0x10", "helper")])

        def capture(last="0", owner="helper", boundary="snapshot"):
            events = [("11", "25"), ("12", "23"), ("10", "0"), ("13", last)]
            corpus.save(self.out / "addresses.csv", "fixture storage phase boundary module address parent_pc samples",
                        [(*key, boundary, "lib", pc, parent, 2) for pc, parent in events])
            corpus.save(self.out / "owners.csv", "record fixture storage phase boundary owner_module owner_pc owner "
                        "evidence samples estimated_ns",
                        [(i, *key, boundary, "lib", pc, owner, "instruction", 2, 10)
                         for i, (pc, _) in enumerate(events, 1)])
            with patch.object(callers.subprocess, "check_output", return_value=code), \
                    patch.object(callers, "resolve", return_value=(resolved, (2, 2))):
                contexts = {("a", "ordinary", "3"): ("0", ((*caller, "a.c:2"), ("b.o", "inline", "a.c:1")))}
                return callers.caller_report(self.out, Path("lib"), None, release, targets, {}, contexts,
                                             {("a", "ordinary"): "read"})

        result = capture()
        self.assertEqual(result["samples"], {"direct": 2, "no_return": 2, "no_rule": 2, "unverified": 2})
        self.assertEqual(result["snapshot"], {"narrowed": 2})
        self.assertEqual(result["unverified"], {"unknown": 2})
        unknown, = corpus.read(self.out / "parser-returns.csv")
        self.assertEqual((unknown["record"], unknown["kind"], unknown["site_owner"]), ("2", "unknown", ""))
        first, *rest = corpus.read(self.out / "parser-callers.csv")
        self.assertEqual((first["caller_object"], first["caller_site"], first["call_pc"]), ("b.o", "a.c:1", "0x20"))
        self.assertEqual(first["compatible_path"], "driver > scan > helper")
        self.assertTrue(all(not r["compatible_path"] and not r["caller"] for r in rest))
        targets[(*key, *helper)] = [(("driver", (caller, ("b.o", "inline"), helper)), {"id": "3"})]
        result = capture()
        self.assertEqual(result["snapshot"], {"no_match": 2})
        self.assertEqual(result["expanded"], {"unique": 2})
        first = corpus.read(self.out / "parser-callers.csv")[0]
        self.assertFalse(first["compatible_path"])
        self.assertEqual(first["source_callers"], "scan > inline")
        self.assertEqual(first["source_path"], "driver > scan > inline > helper")
        for_prepared = capture(boundary="prepared")
        self.assertEqual(for_prepared["prepared_expanded"], {"unique": 2})
        self.assertEqual(for_prepared["prepared"], result["snapshot"])
        self.assertEqual(for_prepared["snapshot"], {})
        self.assertEqual(corpus.read(self.out / "parser-callers.csv")[0]["source_path"], first["source_path"])
        for invalid in (dict(last="25"), dict(owner="other")):
            with self.assertRaises(ValueError):
                capture(**invalid)

    def test_line_tables_require_identical_code_and_owner(self):
        release = {1: ("a", b"123"), 4: ("b", b"4"), 7: ("c", b"5")}
        debug = {1: ("a", b"123"), 4: ("b", b"3"), 7: ("d", b"5")}
        with patch.object(lines, "linkage", return_value={}), patch.object(
                lines, "functions", side_effect=[release, debug]), patch.object(
                lines, "lookup", return_value={2: [("inline", "x:12"), ("a", "y:3")]}) as lookup:
            sites, coverage = lines.resolve("release", "debug", {2, 4, 6, 7})
        lookup.assert_called_once_with("debug", [2])
        self.assertEqual(coverage, (3, 1))
        self.assertEqual([sites[n][0] for n in (2, 4, 6, 7)],
                         ["source", "different_code", "unknown", "different_code"])
        self.assertEqual(sites[2][1], "a")

    def test_sampled_instructions_require_exact_bytes_boundaries_and_owners(self):
        symbol = {16: ("scan", bytes.fromhex("48 89 c0 c3"))}
        listing = "  10: 48 89 c0    \tmovq\t%rax, %rax\n  13: c3  \tretq\n"
        def decode(text=listing, pc=16, name="scan"):
            with patch.object(lines, "functions", return_value=symbol), \
                    patch.object(lines.subprocess, "check_output", return_value=text):
                return lines.sampled_instructions(Path("lib"), {pc: name})
        self.assertEqual(decode(), {16: ("0x0", "48 89 c0", "movq %rax, %rax")})
        self.assertEqual(decode(pc=19), {19: ("0x3", "c3", "retq")})
        for pc, owner, text in ((17, "scan", listing), (16, "other", listing), (16, "scan", listing * 2),
                                (16, "scan", listing.replace("89", "88")), (19, "scan", "13: c3 90\tretq"),
                                (16, "scan", "10: 48 89 c0\t<unknown>")):
            with self.assertRaises(ValueError):
                decode(text, pc, owner)
        symbol[16] = ("scan", bytes.fromhex("c0 03 5f d6"))
        arm = "unit: file format elf64-littleaarch64\n  10: d65f03c0   \tret"
        self.assertEqual(decode(arm), {16: ("0x0", "c0 03 5f d6", "ret")})

    def test_instruction_costs_exclude_inferred_calls_and_keep_storage_separate(self):
        events = [("a", storage, "snapshot", "phase", "lib", "11", 1)
                  for storage in ("ordinary", "ordinary", "packed")]
        events.append(("a", "ordinary", "snapshot", "phase", "libc", "99", 2))
        corpus.save(self.out / "addresses.csv", "fixture storage boundary phase module address samples", events)
        rows = [(i, *r[:4], "instruction" if i < 4 else "transfer_call",
                 "lib", "read", "0x11", "read > scan", "", "", r[-1], 10) for i, r in enumerate(events, 1)]
        def check(data, expected=3):
            corpus.save(self.out / "owners.csv", "record fixture storage boundary phase evidence owner_module "
                        "owner owner_pc path context_function context_site samples estimated_ns", data)
            with patch.object(lines, "sampled_instructions", return_value={17: ("0x1", "c3", "retq")}) as decode:
                report = lines.instruction_report(self.out, Path("runner"), Path("lib"), expected)
                decode.assert_called_once_with(Path("lib"), {17: "read"})
                return report
        self.assertEqual(check(rows), dict(addresses=1, samples=3, without_line=3))
        totals = corpus.read(self.out / "instructions.csv")
        self.assertEqual([(r["storage"], int(r["samples"]), float(r["estimated_ns"])) for r in totals],
                         [("ordinary", 2, 20), ("packed", 1, 10)])
        with self.assertRaisesRegex(ValueError, "totals"):
            check(rows, 5)
        for index, value in ((0, 9), (6, "external"), (7, "other"), (8, "0x12"), (12, 2)):
            altered = [list(r) for r in rows]
            altered[1][index] = value
            with self.assertRaises(ValueError):
                check(altered)

    def test_external_symbols_require_exact_unambiguous_ranges(self):
        labels = {n: [("", "")] for n in (15, 16, 20, 24, 31, 32, 34, 48)}
        listing = ("0000 FDE cie=0000 pc=0010...0020\n"
                   "0001 FDE cie=0000 pc=0018...001f\n"
                   "0002 FDE cie=0000 pc=0020...0030\n")
        aliases = {16: {"memmove", "memcpy"}, 33: {"memset"}}
        with patch.object(lines, "lookup", return_value=labels), patch.object(
                lines.subprocess, "check_output", return_value=listing):
            sites = lines.external_sites(str(Path(__file__).resolve()), labels, aliases)
        self.assertEqual({pc for pc, data in sites.items() if data[0] == "external_entry"}, {16, 20, 31})
        self.assertEqual(sites[20][1], "memcpy/memmove")
        self.assertEqual(sites[24][2], "")
        self.assertEqual(sites[34][2], "0x20")
        self.assertEqual(lines.external_sites("unknown", [10], {})[10][0], "unknown")

    def test_transfer_sampling_needs_one_constant_unwind_rule_and_an_exact_call(self):
        frame = "0000 FDE cie=0000 pc=0010...0020\n  DW_CFA_nop:\n\n  0x10: CFA=RSP+8: RIP=[CFA-8]\n\n"
        entries = {"unit": {16: {"memmove", "memcpy"}}}
        with patch.object(lines.subprocess, "check_output", return_value=frame):
            self.assertEqual(lines.transfer_ranges(entries), {"unit": {16: 32}})
        for invalid in [frame.replace("RSP+8", "RSP+16"), frame + frame,
                        frame.replace("\n\n", "\n  0x18: CFA=RSP+16: RIP=[CFA-8]\n\n"),
                        frame + frame.replace("0010", "0018")]:
            with patch.object(lines.subprocess, "check_output", return_value=invalid):
                self.assertEqual(lines.transfer_ranges(entries), {})
        listing = ("   100: e8 0b 00 00 00  callq 0x110 <memcpy@plt>\n"
                   "   105: e9 06 00 00 00  jmp 0x110 <memcpy@plt>\n"
                   "   10a: e8 01 00 00 00  callq 0x110 <memset@plt>\n")
        with patch.object(lines, "linkage", return_value={272: ("0x110", "memcpy@plt")}), patch.object(
                lines.subprocess, "check_output", return_value=listing):
            self.assertEqual(lines.transfer_calls("unit"), {261: (256, "memcpy")})

    def test_shared_tail_requires_a_direct_branch_and_an_isolated_return(self):
        branches = "  80: jb 0x40 <local>\n  82: jmp 0x87 <local>\n"
        body = "  30: nop\n  40: movq %rax, %rdi\n  43: retq\n  44: nop\n"
        frames = [(48, 80), (128, 144)]
        def find(source=branches, leaf=body, safe=frames):
            with patch.object(lines.subprocess, "check_output", side_effect=[source, leaf]):
                return lines.shared_returns("lib", {128: 144}, safe)

        self.assertEqual(find(), {128: (64, 68)})
        self.assertEqual(find(safe=frames[1:]), {})
        self.assertEqual(find(source=branches.replace("jb", "callq")), {})
        self.assertEqual(find(source=branches.replace("0x40", "0x41")), {})
        for op in ("jmp", "callq", "ud2"):
            self.assertEqual(find(leaf=body.replace("movq", op)), {})
        self.assertEqual(find(leaf=body.replace("retq", "nop")), {})
        with patch.object(lines.subprocess, "check_output", side_effect=[branches, body, "  90: jmp 0x40", body]):
            self.assertEqual(lines.shared_returns("lib", {128: 144, 144: 148}, frames), {})
        shared = {"lib": {128: (64, 68, {"memset"})}}
        env = lines.sample_environment({"lib": {128: {"memset"}}}, {"lib": {128: 144}}, shared)
        self.assertEqual(env["MPD_SAMPLE_memset"], "80-90:40-44")

    def test_shared_instruction_needs_matching_direct_caller(self):
        key = ("a", "ordinary", "snapshot")
        timing = {key: dict(median_ns="120", samples="4", workload="parse")}
        event = dict(fixture="a", storage="ordinary", boundary="snapshot", phase="read", samples="1",
                     module="libc", address="42", return_module="parser", return_pc="35")
        sites = {("libc", n): ("external", "0x30", "", "", "", "") for n in (66, 68)}
        caller = ("source", "read", "0x28", [("copy", "x:2"), ("read", "x:1")])
        def report(rows):
            with patch.object(lines, "transfer_calls", return_value={53: (48, "memset"), 69: (64, "memcpy")}), \
                    patch.object(lines, "resolve", return_value=({48: caller}, (1, 1))):
                return lines.transfer_report(self.out, rows, sites, timing, Path("runner"), Path("parser"), None,
                                             {"libc": {128: 144}}, {"libc": {128: (64, 68, {"memset"})}})
        status, direct = report([event, dict(event, return_pc="45"), dict(event, return_pc="36"),
                                 dict(event, return_pc="0", return_module="")])
        self.assertEqual(status, {"direct": 1})
        self.assertEqual(direct, {0: ("memset", "parser", 48, "read", caller[-1])})
        record, = corpus.read(self.out / "transfer-sites.csv")
        self.assertEqual((record["range"], record["owner"]), ("shared", "read"))
        with self.assertRaisesRegex(ValueError, "transfer return"):
            report([dict(event, address="44")])

    def test_cpu_quota_uses_current_group_and_handles_missing_or_reset_counters(self):
        membership = self.out / "cgroup"
        self.assertIsNone(corpus.cpu_stat_path(membership, self.out))
        for line in ("0::/../other", "0:://other", "1:cpu:/old"):
            membership.write_text(line)
            self.assertIsNone(corpus.cpu_stat_path(membership, self.out))
        membership.write_text("0::/worker\n")
        stat = corpus.cpu_stat_path(membership, self.out)
        self.assertEqual(stat, self.out / "worker/cpu.stat")
        self.assertIsNone(corpus.cpu_stat(stat))
        stat.parent.mkdir()
        for invalid in ("usage_usec 0\n", "nr_periods -1\nnr_throttled 4\nthrottled_usec 30\n"):
            stat.write_text(invalid)
            self.assertIsNone(corpus.cpu_stat(stat))
        stat.write_text("nr_periods 10\nnr_throttled 4\nthrottled_usec 30\n")
        values = corpus.cpu_stat(stat)
        self.assertEqual(corpus.cpu_delta((6, 2, 10), values), (4, 2, 20))
        self.assertEqual(corpus.cpu_delta(values, values), (0, 0, 0))
        for before in (None, (11, 0, 0)):
            self.assertEqual(corpus.cpu_delta(before, values), ("", "", ""))

    def test_cpu_ticks_ignore_guest_time_and_reject_resets(self):
        stat = self.out / "stat"
        self.assertIsNone(corpus.core_ticks(1, stat))
        stat.write_text("cpu  900 0 0 0 0 0 0 0\ncpu10 8 8 8 8 8 8 8 8\n"
                        "cpu1 20 1 4 90 2 0 1 8 15 1\ncpu0 2 0 0 0 0 0 0 0\n")
        before = corpus.core_ticks(1, stat)
        self.assertEqual(before, (20, 1, 4, 90, 2, 0, 1, 8))
        self.assertEqual(corpus.core_ticks(0, stat), (2, 0, 0, 0, 0, 0, 0, 0))
        self.assertIsNone(corpus.core_ticks(2, stat))
        self.assertIsNone(corpus.core_ticks("", stat))
        stat.write_text("cpu1 23 1 5 93 2 0 1 10 18 2\n")
        after = corpus.core_ticks(1, stat)
        self.assertEqual(corpus.core_delta(before, after), (9, 2))
        self.assertEqual(corpus.core_delta(after, after), (0, 0))
        for invalid in ("cpu1 1 2\n", "cpu1 1 2 3 4 5 6 7 -1\n", "cpu1 1 2 3 4 5 6 7 ?\n"):
            stat.write_text(invalid)
            self.assertIsNone(corpus.core_ticks(1, stat))
        for a, b in ((after, before), (None, before), (after, None), (before, (45, 1, 5, 95, 1, 0, 1, 10))):
            self.assertEqual(corpus.core_delta(a, b), ("", ""))

    def test_profile_defers_retries_and_preserves_partial_traces(self):
        profile = runpy.run_path(str(Path(__file__).with_name("profile-native.py")))["profile"]
        rows = {name: ((name,), (), "") for name in ("a", "b")}
        memory = {"ordinary": {name: {"workload": "read"} for name in rows}}
        actions = []

        def run(*args, **kwargs):
            name, action, scope = args[2][0], args[3], args[4]
            actions.append((name, action, scope))
            bad = action == "time" and name == "a"
            self.assertEqual(args[0], "sampler" if action == "sample" else "timer")
            return 100, 91 if bad else 100, [(1, 100, 100)], [
                ("pc", "read", "app", "1", "", "0", "", "0", "", "0"),
                ("pc", "outside-batch", "clock", "2", "", "0", "", "0", "", "0")]

        quota = iter([(10, 4, 30), (13, 6, 42)] * 6)
        with patch.dict(profile.__globals__, measure=run, cpu_stat=lambda path: next(quota)):
            profile(self.out, "timer", "sampler", None, rows, memory)
        checks = corpus.read(self.out / "clock-checks.csv")
        self.assertEqual([r["decision"] for r in checks], ["clock_gap", "accepted"] * 2 + ["accepted"] * 2)
        self.assertTrue(all(r["cgroup_throttled_us"] == "12" for r in checks))
        self.assertTrue(all(r["cpu_ticks"] == r["steal_ticks"] == "" for r in checks))
        self.assertEqual(len(corpus.read(self.out / "timing.csv")), 4)
        self.assertEqual(len(corpus.read(self.out / "addresses.csv")), 4)
        self.assertEqual(len(corpus.read(self.out / "outside-batch.csv")), 4)
        self.assertTrue(all(r["samples"] == r["outside_batch"] == "1"
                            for r in corpus.read(self.out / "timing.csv")))
        self.assertEqual(actions[:3], [("a", "time", "snapshot"), ("b", "time", "snapshot"),
                                      ("b", "sample", "snapshot")])
        self.assertEqual(sum(a == "long" for _, a, _ in actions), 2)
        with patch.dict(profile.__globals__, measure=lambda *args: (100, 90, [], [])):
            with self.assertRaisesRegex(ValueError, "persistent clock gaps"):
                profile(self.out, None, None, None, rows, memory)
        self.assertEqual(len(corpus.read(self.out / "clock-checks.csv")), 12)

    def test_profile_cpu_rotation_restores_affinity_even_on_failure(self):
        profile = runpy.run_path(str(Path(__file__).with_name("profile-native.py")))["profile"]
        rows = {"a": (("a",), (), "")}
        memory = {"ordinary": {"a": {"workload": "read"}}}
        active = []
        samples = []

        def execute(*args, **kwargs):
            samples.append((args[3], active[-1]))
            gap = args[3] == "time"
            return 100, 91 if gap else 100, [(1, 100, 100)], [
                ("pc", "read", "lib", "1", "", "0", "parser", "12", "", "0")]

        system = profile.__globals__["os"]
        ticks = iter([(10, 0, 0, 0, 0, 0, 0, 1), (12, 0, 0, 0, 0, 0, 0, 2)] * 4)
        with patch.object(system, "sched_getaffinity", return_value={7, 2}), \
                patch.object(system, "sched_setaffinity", side_effect=lambda pid, cpus: active.append(cpus)), \
                patch.dict(profile.__globals__, measure=execute, core_ticks=lambda cpu: next(ticks)):
            self.assertEqual(profile(self.out, None, None, "lib", rows, memory, rotate_cpus=True), (2, 7))
            self.assertEqual(active, [{2}, {7}, {2, 7}])
            self.assertEqual([r["cpu"] for r in corpus.read(self.out / "clock-checks.csv")], ["2", "2", "7", "7"])
            self.assertTrue(all((r["cpu_ticks"], r["steal_ticks"]) == ("3", "1")
                                for r in corpus.read(self.out / "clock-checks.csv")))
            self.assertTrue(all(cpus == {7} for action, cpus in samples if action == "sample"))
            self.assertTrue(all(r["parent_pc"] == "12" and r["return_pc"] == "0" and not r["return_module"]
                                for r in corpus.read(self.out / "addresses.csv")))
            active.clear()
            with patch.dict(profile.__globals__, measure=lambda *args: (100, 90, [], []), core_ticks=lambda cpu: None):
                with self.assertRaisesRegex(ValueError, "persistent clock gaps"):
                    profile(self.out, None, None, "lib", rows, memory, rotate_cpus=True)
            self.assertEqual(active, [{2}, {7}, {2}, {2, 7}])

    def test_transfer_site_requires_matching_operation_and_return_pc(self):
        key = ("a", "ordinary", "snapshot")
        timing = {key: dict(median_ns="120", samples="4", workload="parse")}
        event = dict(fixture="a", storage="ordinary", boundary="snapshot", phase="read", samples="2",
                     module="libc", address="18", return_module="parser", return_pc="35")
        sites = {("libc", 24): ("external_entry", "0x10", "memcpy/memmove", "", "", "")}
        caller = ("source", "read", "0x28", [("copy", "x:2"), ("read", "x:1")])
        def report(rows):
            with patch.object(lines, "transfer_calls", return_value={53: (48, "memcpy"), 69: (64, "memset")}), \
                    patch.object(lines, "resolve", return_value=({48: caller}, (1, 1))):
                return lines.transfer_report(self.out, rows, sites, timing, Path("runner"), Path("parser"),
                                             None, {"libc": {16: 32}})
        result, direct = report([event, dict(event, return_pc="45")])
        self.assertEqual(result, {"direct": 2, "unverified": 2})
        self.assertEqual(direct, {0: ("memcpy", "parser", 48, "read", caller[-1])})
        rows = corpus.read(self.out / "transfer-sites.csv")
        self.assertEqual(sum(float(r["estimated_self_ns"]) for r in rows), 120)
        known, = [r for r in rows if r["status"] == "direct"]
        self.assertEqual((known["operation"], known["path"], known["site"]), ("memcpy", "read > copy", "x:2"))
        other, = [r for r in rows if r["status"] == "unverified"]
        self.assertFalse(other["operation"] or other["site"])
        with self.assertRaisesRegex(ValueError, "transfer return"):
            report([dict(event, return_module="")])
        with self.assertRaisesRegex(ValueError, "transfer return"):
            report([dict(event, address="20")])

    def test_owner_uses_event_identity_for_shared_instruction(self):
        key = ("a", "ordinary", "snapshot")
        timing = {key: dict(median_ns="120", samples="6", workload="parse")}
        event = dict(fixture="a", storage="ordinary", boundary="snapshot", phase="read", samples="1",
                     module="libc", address="18", operation="", origin="0")
        events = [event, dict(event, operation="fread", origin="14", samples="2"),
                  dict(event, samples="2"), dict(event, address="28")]
        sites = {("libc", 24): ("external_entry", "0x10", "memcpy/memmove"), ("libc", 40): ("external", "", "")}
        stacks = {k: [] for k in sites}
        callers = {20: [("read_at", ""), ("seed", "x:1")]}
        direct = {i: ("memcpy", "parser", 48, "load", [("copy", "x:2"), ("load", "x:3")]) for i in (0, 1)}

        def summarize(rows):
            return lines.owner_report(self.out, rows, timing, sites, stacks, Path("runner"), Path("parser"),
                                      callers, direct)

        self.assertEqual(summarize(events), {"transfer_call": 1, "driver_call": 2, "external_entry": 2,
                                             "unassigned": 1})
        rows = corpus.read(self.out / "owners.csv")
        self.assertEqual([r["record"] for r in rows], ["1", "2", "3", "4"])
        self.assertEqual([r["path"] for r in rows], ["load > copy", "seed > read_at", "memcpy/memmove", ""])
        self.assertEqual([r["context_site"] for r in rows], ["x:2", "x:1", "", ""])
        self.assertEqual([r["operation"] for r in rows], ["memcpy", "fread", "", ""])
        self.assertEqual([r["owner_pc"] for r in rows], ["0x30", "0x14", "0x18", ""])
        for records in (rows, corpus.read(self.out / "owner-totals.csv")):
            self.assertEqual(sum(float(r["estimated_ns"]) for r in records), 120)
        with self.assertRaisesRegex(ValueError, "Owner sample totals"):
            summarize(events[:-1])

    def test_cost_shares_keep_external_and_unassigned_samples(self):
        key = ("media", "ordinary", "snapshot")
        corpus.save(self.out / "timing.csv", "fixture storage boundary workload median_ns samples",
                    [(*key, "parse", 120, 6), (*key[:2], "prepared", "parse", 5, 1)])
        columns = "record fixture storage boundary workload evidence owner_module samples estimated_ns"
        data = [(1, *key, "parse", "transfer_call", "library", 2, 40),
                (2, *key, "parse", "driver_call", "runner", 1, 20),
                (3, *key, "parse", "external_entry", "libc", 2, 40),
                (4, *key, "parse", "unassigned", "", 1, 20),
                (5, *key[:2], "prepared", "parse", "instruction", "library", 1, 5)]
        def verify(rows):
            corpus.save(self.out / "owners.csv", columns, rows)
            return lines.workload_costs(self.out, Path("runner"), Path("library"))
        self.assertEqual(verify(data), {"snapshot": dict(parser=2, driver=1, external=2, unassigned=1),
                                        "prepared": dict(parser=1)})
        first, second = corpus.read(self.out / "owner-breakdown.csv")
        self.assertEqual(float(first["parser_ns"]), 40)
        self.assertEqual(float(first["driver_pct"]), 16.6667)
        self.assertEqual(float(second["parser_pct"]), 100)
        for bad in [data[:-1], data + data[-1:], [(*data[0][:-1], 60), *data[1:]],
                    [*data[:1], (*data[1][:-3], "library", 1, 20), *data[2:]]]:
            with self.assertRaisesRegex(ValueError, "owner"):
                verify(bad)

    def test_variable_scan_checks_decision_and_first_marker_offset(self):
        p = self.out / "a.m3u8"
        rows = {p.name: ((p.name, str(p)), (), "")}
        def verify(content, result, hits, braces, consumed, *, miss=0, sampled=True):
            p.write_bytes(content)
            workload = "hls_packed_media_context" if result else "hls_compact_media"
            corpus.save(self.out / "timing.csv", "fixture storage boundary workload",
                        [(p.name, "ordinary", "snapshot", workload), (p.name, "ordinary", "prepared", workload)])
            corpus.save(self.out / "owners.csv", "fixture storage boundary phase samples estimated_ns",
                        [(p.name, "ordinary", "snapshot", "hls-variable-scan", 3, 5)] if sampled else [])
            corpus.save(self.out / "delimiter-search.csv",
                        "fixture storage phase owner caller first second miss searches consumed_bytes loaded_bytes",
                        [(p.name, "ordinary", "hls-variable-scan", "driver", "uses_hls_variables",
                          hits, braces, miss, hits + braces + miss, consumed, consumed + 2)])
            return work.variable_scans(self.out, rows)
        self.assertEqual(verify(b"#foo{bar{$id}", True, 1, 2, 9)["references"], 1)
        self.assertEqual(verify(b"##EXT-X-DEFINE:x{$", True, 2, 0, 2)["definitions"], 1)
        self.assertEqual(verify(b"#ext-x-define:{", False, 1, 1, 15, miss=1, sampled=False)["absent"], 1)
        row, = corpus.read(self.out / "hls-variable-scans.csv")
        self.assertEqual((row["samples"], row["decision"]), ("0", "absent"))
        for invalid in [(True, 1, 2, 8), (False, 1, 2, 9), (True, 0, 2, 9)]:
            with self.assertRaisesRegex(ValueError, "variable"):
                verify(b"#foo{bar{$id}", *invalid)

    def test_sample_loss_rejected_and_inlining_charged_once(self):
        corpus.save(self.out / "timing.csv", "fixture storage boundary workload median_ns thread_ns samples outside_batch",
                    [("a", "packed", "prepared", "parse", 120, 120, 3, 0)])
        corpus.save(self.out / "outside-batch.csv", "fixture storage boundary phase samples", [])
        source = ("source", "outer", "0x1", [("inner", "file:2"), ("outer", "file:1")])
        def run(count):
            corpus.save(self.out / "addresses.csv", "fixture storage boundary phase module address operation origin samples",
                        [("a", "packed", "prepared", "parse", "lib", "2", "", "0", count)])
            with patch.object(lines, "resolve", return_value=({2: source}, (1, 1))):
                return lines.attribute(self.out, Path("runner"), Path("lib"), None)
        with self.assertRaises(ValueError):
            run(2)
        result = run(3)
        self.assertEqual(result["samples"], {"source": 3})
        self.assertEqual(result["owner_samples"], {"instruction": 3})
        assigned, = corpus.read(self.out / "owners.csv")
        self.assertEqual((assigned["owner"], assigned["path"]), ("outer", "outer > inner"))
        self.assertEqual(len(corpus.read(self.out / "inline-frames.csv")), 2)
        row, = corpus.read(self.out / "hotspots.csv")
        self.assertEqual((row["owner"], row["function"], float(row["estimated_self_ns"])), ("outer", "inner", 120))
        source = ("symbol", "outer", "0x1", [("inner", ""), ("outer", "file:1")])
        self.assertEqual(run(3)["resolution"], {"caller_source": 3})
        row, = corpus.read(self.out / "observations.csv")
        self.assertEqual((row["function"], row["site"], row["context_depth"], row["context_site"]),
                         ("inner", "", "1", "file:1"))
        source = ("unknown", "", "", [])
        self.assertEqual(run(3)["resolution"], {"unknown": 3})
        self.assertEqual(corpus.read(self.out / "unresolved.csv"), corpus.read(self.out / "observations.csv"))

    def test_driver_context_preserves_stripped_leaf_and_excludes_clocks(self):
        key = ("a", "ordinary", "snapshot")
        corpus.save(self.out / "timing.csv", "fixture storage boundary workload median_ns thread_ns samples outside_batch",
                    [(*key, "parse", 90, 90, 3, 1)])
        corpus.save(self.out / "outside-batch.csv", "fixture storage boundary phase samples",
                    [(*key, "outside-batch", 1)])
        def run(phase="hls-history-read", origin="14"):
            corpus.save(self.out / "addresses.csv", "fixture storage boundary phase module address operation origin samples",
                        [(*key, phase, "libc", "22", "fread", origin, 3)])
            with patch.object(lines, "lookup", return_value={20: [("read_at", ""), ("seed", "x:1")]}):
                return lines.attribute(self.out, Path("runner"), Path("lib"), None)
        result = run()
        self.assertEqual(result["driver_samples"], {"fread": 3})
        self.assertEqual(result["owner_samples"], {"driver_call": 3})
        self.assertEqual(result["resolution"], {"module": 3})
        self.assertEqual(result["outside_batch"], 1)
        row, = corpus.read(self.out / "driver-calls.csv")
        self.assertEqual(row, corpus.read(self.out / "unresolved.csv")[0])
        self.assertEqual((row["function"], row["driver_path"], row["driver_site"]), ("", "seed > read_at", ""))
        self.assertEqual((row["driver_context_depth"], row["driver_context_function"], row["driver_context_site"]),
                         ("1", "seed", "x:1"))
        self.assertEqual([(r["function"], r["site"]) for r in corpus.read(self.out / "driver-frames.csv")],
                         [("read_at", ""), ("seed", "x:1")])
        with self.assertRaisesRegex(ValueError, "invalid sample phase"):
            run("outside-batch")
        with self.assertRaisesRegex(ValueError, "incomplete driver call"):
            run(origin="0")
        corpus.save(self.out / "outside-batch.csv", "fixture storage boundary phase samples", [])
        with self.assertRaisesRegex(ValueError, "sample totals"):
            run()

    def test_coverage_cannot_hide_missing_or_duplicate_inputs(self):
        parser = argparse.ArgumentParser()
        corpus.coverage_options(parser)
        self.assertTrue(parser.parse_args([]).require_full_corpus)
        self.assertFalse(parser.parse_args(["--allow-partial"]).require_full_corpus)
        p = self.out / "input.mpd"
        p.write_bytes(b"<MPD/>")
        line = f"synthetic/comment-4mib.mpd\t{p}\n"
        path = self.out / "list.tsv"
        path.write_text(line)
        with self.assertRaisesRegex(ValueError, "Missing"):
            corpus.inputs(path, self.out, True)
        rows, coverage = corpus.inputs(path, self.out, False)
        self.assertEqual(coverage["matched"], 1)
        p.write_bytes(b"<MPD />")
        with self.assertRaisesRegex(ValueError, "changed"):
            corpus.verify_inputs(rows, {})
        path.write_text(line * 2)
        with self.assertRaisesRegex(ValueError, "duplicate"):
            corpus.inputs(path, self.out, False)

    def test_linked_history_and_library_hashes(self):
        current = self.out / "current"
        previous = self.out / "previous"
        current.write_bytes(b"new")
        previous.write_bytes(b"old")
        name, history = "update.m3u8", "previous.m3u8"
        catalog = [dict(fixture=name, previous=history, sha256=corpus.digest(current)),
                   dict(fixture=history, previous="", sha256=corpus.digest(previous))]
        fixtures = self.out / "list.tsv"
        def registry(path):
            if path.name == "historical-hls.csv":
                return catalog
            if path.name == "expected-historical-content.csv":
                return [dict(fixture=r["fixture"], content_fingerprint="0") for r in catalog]
            return []
        with patch.object(corpus, "read", side_effect=registry):
            for files, error in [([current], "history"), ([current, current], "mismatched bytes"),
                                 ([previous, current], "mismatched bytes")]:
                fixtures.write_text("\t".join([name, *map(str, files)]))
                with self.assertRaisesRegex(ValueError, error):
                    corpus.inputs(fixtures, self.out, False)
            fixtures.write_text(f"{name}\t{current}\t{previous}\n{history}\t{previous}")
            rows, _ = corpus.inputs(fixtures, self.out, True)
            with self.assertRaisesRegex(ValueError, "artifact changed"):
                corpus.verify_inputs(rows, {current: corpus.digest(previous)})
            previous.write_bytes(b"bad")
            with self.assertRaisesRegex(ValueError, "input changed"):
                corpus.verify_inputs(rows, {})

    def test_local_rfc_recovers_only_the_seven_document_examples(self):
        examples = runpy.run_path(str(corpus.CORPUS / "fetch_historical_hls.py"))["read_document_examples"]
        source = self.out / "rfc8216.txt"
        source.write_bytes("".join(f"8.{i}.  Example\r\n   #EXTM3U\r\n   {i}.ts\r\n"
                                   for i in range(1, 8)).encode())
        unavailable = {}
        def offline(url, limit):
            self.assertEqual(url, examples.__globals__["APPLE_LL_HLS"])
            raise OSError("offline")

        with patch.dict(examples.__globals__, fetch=offline):
            actual = examples(unavailable, source)
            self.assertEqual(actual, {f"rfc8216-8-{i}.m3u8": f"#EXTM3U\n{i}.ts\n".encode() for i in range(1, 8)})
            self.assertEqual(unavailable, {"apple-ll-hls.m3u8": "offline"})
            with self.assertRaisesRegex(OSError, "offline"):
                examples(None, source)
            source.write_bytes(b"8.1. Missing playlists")
            with self.assertRaisesRegex(ValueError, "seven playlist examples"):
                examples({}, source)
            source.unlink()
            with self.assertRaises(FileNotFoundError):
                examples({}, source)

    def test_partial_downloads_never_hide_corrupt_or_missing_local_data(self):
        with patch.object(sys, "path", [str(corpus.CORPUS), *sys.path]):
            materialize = runpy.run_path(str(corpus.CORPUS / "materialize_historical_corpus.py"))["main"]
        row = dict(fixture="archive/test.m3u8", archive_name="test.m3u8", bytes="1", sha256="0" * 64,
                   source="apple", provenance="unused")
        def registry(name):
            return [row] if name == "historical-hls.csv" else []
        def unavailable(*args):
            raise OSError("offline")
        def run(fetch, *options):
            argv = ["prepare", "--output", str(self.out), *options]
            with patch.object(sys, "argv", argv), patch.dict(materialize.__globals__, read_catalog=registry,
                    read_document_examples=lambda *args: {}, fetch=fetch):
                materialize()
        with self.assertRaisesRegex(OSError, "offline"):
            run(unavailable)
        run(unavailable, "--allow-unavailable-hls")
        self.assertEqual(corpus.read(self.out / "unavailable.csv"),
                         [dict(fixture="archive/test.m3u8", error="offline")])
        with self.assertRaisesRegex(ValueError, "yielded"):
            run(lambda *args: b"x", "--allow-unavailable-hls")
        with self.assertRaises(FileNotFoundError):
            run(unavailable, "--hls-source", str(self.out), "--allow-unavailable-hls")
        self.assertFalse((self.out / "additional.tsv").exists())
        self.assertFalse((self.out / "unavailable.csv").exists())

    def test_xml_vector_paths_reconcile_whitespace_and_prefixes(self):
        events = [("input", 1, 41), ("vector", 4, 64), ("ascii", 2, 32),
                  ("prefix", 2, 4), ("scalar", 2, 5), ("two", 1, 2), ("three", 1, 3),
                  ("first", 1, 0), ("gap", 1, 4), ("clean", 1, 16), ("filter", 3, 48),
                  ("whitespace", 1, 16), ("leading", 1, 16), ("other", 1, 16)]

        def summarize(values, kind="xml"):
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes",
                        [("a", "ordinary", "read", "outer", "inner", "parent", kind + "." + op, n, size)
                         for op, n, size in values])
            work.summarize(self.out)
            return corpus.read(self.out / "xml-vector-blocks.csv")

        row, = summarize(events)
        self.assertEqual((row["owner"], row["function"], row["caller"]), ("outer", "inner", "parent"))
        self.assertEqual([int(row[k]) for k in ("vector_loads", "clean_blocks", "only_whitespace",
                                                "leading_high", "other_exceptions", "filters")],
                         [4, 1, 1, 1, 1, 3])
        for i in range(9, len(events)):
            with self.subTest(event=events[i]), self.assertRaisesRegex(ValueError, "XML vector"):
                summarize(events[:i] + events[i+1:])
        with self.assertRaisesRegex(ValueError, "XML vector"):
            summarize([*events[:-1], ("other", 1, 15)])
        with self.assertRaisesRegex(ValueError, "unknown counter"):
            summarize(events, "utf8")
        # A forbidden control at the first byte has an empty prefix.
        bad = [("input", 1, 16), ("vector", 1, 16), ("prefix", 1, 0), ("filter", 1, 16),
               ("other", 1, 16), ("rejected", 1, 16)]
        row, = summarize(bad)
        self.assertEqual(row["other_exceptions"], "1")
        self.assertEqual(list(summarize([("input", 1, 1), ("tail", 1, 1)])), [])

    def test_work_reconciles_bytes_and_events_per_owner(self):
        def totals(records):
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes",
                        [("a", "ordinary", "read", "outer", "inner", "parent", *r) for r in records])
            return work.summarize(self.out)
        events = [("delimiter.search", 3, 60), ("delimiter.vector", 2, 32),
                  ("delimiter.depth1", 2, 32),
                  ("delimiter.first", 1, 4), ("delimiter.second", 1, 15),
                  ("delimiter.miss", 1, 2), ("delimiter.ahead", 2, 13), ("delimiter.scalar", 1, 2),
                  ("xml.input", 2, 32), ("xml.vector", 2, 32), ("xml.ascii", 1, 16),
                  ("xml.clean", 1, 16), ("xml.filter", 1, 16), ("xml.other", 1, 16),
                  ("xml.prefix", 1, 8), ("xml.scalar", 1, 3), ("xml.tail", 1, 1),
                  ("xml.rejected", 1, 4), ("xml.three", 1, 3), ("xml.first", 1, 8)]
        self.assertEqual(totals(events), dict(searches=3, validations=2, xml_vector_bytes=32, transfer_bytes={},
                                              compact_rows=0, metadata_checks=0, metadata_equal=0,
                                              geometry_checks=0, geometry_rejections=0,
                                              hls_retention_batches=0, hls_retention_events=0,
                                              hls_snapshot_tags=0, xml_control_searches=0, xml_cleanup_checks=0,
                                              hls_variable_visits=0, hls_variable_references=0,
                                              sized_segments=0, sized_parts=0, stable_segments=0,
                                              utf8_runs=1, utf8_grouped_scalars=0, utf8_grouped_bytes=0,
                                              joined_urls=0, joined_url_bytes=0,
                                              attribute_scans=0, attribute_searches=0, attribute_body_bytes=0,
                                              assignment_attempts=0, assignment_prefix_bytes=0,
                                              hls_lines=0, hls_trim_calls=0, hls_kept_bytes=0,
                                              hls_durations=0, hls_fraction_reads=0, hls_attribute_reads=0,
                                              hls_part_fields=0, hls_range_reads=0, hls_fast_ranges=0,
                                              hls_decimal_reads=0, hls_decimal_fallbacks=0,
                                              url_marker_reads=0, url_scheme_reads=0,
                                              long_comparisons=0, long_comparison_bytes=0,
                                              hls_segment_rows=0, hls_part_rows=0, hls_pending_parts=0,
                                              transfer_calls=0, empty_transfers=0,
                                              history_bytes=0, media_ascii_bytes=0, url_scans=0, url_scalar_bytes=0,
                                              hls_tags=0, hls_extinf=0, xml_references=0, xml_reference_hits=0,
                                              xml_reference_bytes=0, affix_scans=0, affix_scalar_bytes=0,
                                              xml_value_calls=0, xml_value_scalars=0, xml_value_plain=0,
                                              xml_entity_values=0, xml_before_entity_bytes=0,
                                              numeric_fields=0, numeric_digits=0, numeric_checked_digits=0,
                                              numeric_rows=0, numeric_steady=0, numeric_rejected=0,
                                              token_reads=0, token_input_bytes=0, token_stored_bytes=0,
                                              text_scans=0, text_body_bytes=0, text_scalar_probes=0,
                                              xml_name_reads=0, xml_name_ranges=0,
                                              xml_qnames=0, xml_qname_single=0, xml_qname_probes=0,
                                              cache_lookups=0, cache_hits=0,
                                              cache_comparisons=0))
        for i, event in enumerate(events):
            with self.subTest(event=event), self.assertRaises(ValueError):
                totals(events[:i] + events[i+1:])
        for event in [("delimiter.wrong", 1, 0), ("xml.vector", 1, 15), ("xml.input", -1, 0),
                      ("utf8.tail", 1, 1), ("delimiter.miss", 1, -1)]:
            with self.assertRaises(ValueError):
                totals([*events, event])
        blocks = [("xml.input", 1, 144), ("xml.vector", 5, 80), ("xml.ascii", 5, 80),
                  ("xml.ascii64", 1, 64), ("xml.clean", 5, 80), ("xml.lookahead", 1, 64)]
        self.assertEqual(totals(blocks)["xml_vector_bytes"], 208)
        row, = corpus.read(self.out / "utf8-validation.csv")
        self.assertEqual((row["ascii_bytes"], row["vector_loads"], row["lookahead_bytes"]), ("144", "13", "64"))
        with self.assertRaisesRegex(ValueError, "incomplete UTF-8"):
            totals([*blocks[:-1], ("xml.lookahead", 1, 63)])
        history = [("history.request", 4, 160), ("history.sequential", 2, 80),
                   ("history.backward", 1, 40), ("history.forward", 1, 15), ("history.full", 1, 100)]
        self.assertEqual(totals(history)["history_bytes"], 235)
        for invalid in [history[1:], history[:3], [("history.request", 4, 134), *history[1:]]]:
            with self.assertRaisesRegex(ValueError, "incomplete history"):
                totals(invalid)
        final = [("delimiter.search", 1, 21), ("delimiter.vector", 2, 32),
                 ("delimiter.depth2", 1, 32),
                 ("delimiter.overlap", 1, 11), ("delimiter.final_miss", 1, 21)]
        self.assertEqual(totals(final)["searches"], 1)
        for invalid in [final[:3] + final[4:], [*final[:3], ("delimiter.overlap", 1, 12), final[4]]]:
            with self.assertRaisesRegex(ValueError, "incomplete delimiter"):
                totals(invalid)

    def test_xml_costs_separate_resume_calls_from_validation_and_follow_direct_helpers(self):
        prefix = ("a", "ordinary")
        key = (*prefix, "tokens")
        call_fields = "fixture storage phase owner callee calls"
        edges = [(*key, "mpd_scan_dash_xml_utf8_resume", "scan_xml", 6),
                 (*key, "scan_xml", "read_name", 2), (*key, "scan_xml", "find_pair", 1),
                 (*key, "scan_xml", "scan_text", 1), (*key, "scan_xml", "scan_cdata", 1),
                 (*prefix, "read", "document", "scan_xml", 1)]
        corpus.save(self.out / "calls.csv", call_fields, edges)
        corpus.save(self.out / "utf8-validation.csv", "fixture storage phase owner kind calls input_bytes",
                    [(*key, "scan_xml", "xml", 1, 49), (*key, "other", "media", 3, 73)])
        corpus.save(self.out / "xml-names.csv", "fixture storage phase owner calls ascii unicode_bytes",
                    [(*key, "read_name", 1, 1, 2), (*key, "read_name", 1, 4, 0)])
        corpus.save(self.out / "xml-attributes.csv", "fixture storage phase owner calls searches body_bytes",
                    [(*key, "scan_xml", 1, 1, 7)])
        corpus.save(self.out / "xml-assignments.csv", "fixture storage phase owner attempts accepted",
                    [(*key, "scan_xml", 1, 1)])
        corpus.save(self.out / "xml-text.csv", "fixture storage phase owner kind calls body_bytes",
                    [(*key, "scan_text", "xmltext", 1, 8), (*key, "scan_cdata", "cdata", 1, 9)])
        fields = "record fixture storage phase boundary evidence path owner_pc samples estimated_ns"
        data = [(1, *key, "snapshot", "instruction", "scan_xml > scan_xml_impl > validate_chars > mpd_utf8_valid", "12", 4, 8),
                (2, *key, "snapshot", "instruction", "scan_xml > scan_open > scan_attribute_value > mpd_find_either_byte", "13", 3, 5),
                (3, *key, "snapshot", "instruction", "scan_xml > scan_open > read_name", "14", 1, 3),
                (4, *key, "snapshot", "instruction", "find_pair", "15", 2, 4),
                (5, *key, "snapshot", "instruction", "other > read_name", "16", 4, 9),
                (6, *prefix, "read", "prepared", "instruction", "scan_xml > write_token", "17", 1, 6)]
        corpus.save(self.out / "owners.csv", fields, data)
        columns = "record fixture storage phase boundary owner status address samples caller_function caller"
        sites = [(4, *key, "snapshot", "find_pair", "direct", "15", 2, "scan_xml_impl", "scan_xml")]
        corpus.save(self.out / "parser-callers.csv", columns, sites)
        prepared = {prefix: "read"}
        self.assertEqual(work.xml_scan_costs(self.out, prepared), {"matched": 11, "unsampled_groups": 1})
        rows = corpus.read(self.out / "xml-scan-costs.csv")
        self.assertEqual(len(rows), 3)
        row, = [r for r in rows if r["phase"] == "tokens"]
        self.assertEqual([row[k] for k in ("calls", "chunk_calls", "validations", "input_bytes", "names", "name_bytes",
                                           "attributes", "attribute_bytes", "text_bytes", "cdata_bytes")],
                         ["6", "6", "1", "49", "2", "7", "1", "7", "8", "9"])
        self.assertEqual([row[k] for k in ("validation_samples", "name_samples", "attribute_samples", "markup_samples",
                                           "records", "estimated_ns", "reader_ns")],
                         ["4", "1", "3", "2", "1 2 3 4", "20.0", ""])
        row, = [r for r in rows if r["boundary"] == "prepared"]
        self.assertEqual((row["token_ns"], row["chunk_calls"]), ("6.0", "0"))
        row, = [r for r in rows if r["status"] == "unsampled"]
        self.assertEqual((row["estimated_ns"], row["samples"], row["records"]), ("", "0", ""))
        for i in (0, 1, 3, 4):
            corpus.save(self.out / "calls.csv", call_fields, edges[:i] + edges[i + 1:])
            with self.assertRaises(ValueError):
                work.xml_scan_costs(self.out, prepared)
        corpus.save(self.out / "calls.csv", call_fields, edges)
        for bad in [[*sites, sites[0]], [(8, *sites[0][1:])], [(*sites[0][:7], "ff", *sites[0][8:])]]:
            corpus.save(self.out / "parser-callers.csv", columns, bad)
            with self.assertRaises(ValueError):
                work.xml_scan_costs(self.out, prepared)
        corpus.save(self.out / "parser-callers.csv", columns, sites)
        corpus.save(self.out / "xml-assignments.csv", "fixture storage phase owner attempts accepted",
                    [(*key, "scan_xml", 1, 0)])
        with self.assertRaises(ValueError):
            work.xml_scan_costs(self.out, prepared)

    def test_xml_costs_preserve_unsourced_inline_samples_and_exclude_other_owners(self):
        for name in ("calls", "utf8-validation", "xml-names", "xml-attributes", "xml-assignments",
                     "xml-text", "parser-callers"):
            corpus.save(self.out / (name + ".csv"), "fixture storage phase", [])
        fields = "record fixture storage phase boundary evidence path owner_pc samples estimated_ns"
        prefix = ("a", "ordinary", "read", "prepared", "instruction")
        paths = ["scan_cdata", "scan_text", "skip_space", "scan_open", "scan_xml_impl", "xml_declaration"]
        entries = [(i, *prefix, "outer > scan_xml > " + fn, str(i), 1, i) for i, fn in enumerate(paths, 1)]
        entries.append((7, *prefix, "other > scan_text", "7", 9, 8))
        corpus.save(self.out / "owners.csv", fields, entries)
        self.assertEqual(work.xml_scan_costs(self.out, {}), {"no_counter": 6})
        row, = corpus.read(self.out / "xml-scan-costs.csv")
        self.assertEqual([row[k] for k in ("status", "calls", "cdata_ns", "text_ns", "space_ns", "open_ns",
                                           "reader_ns", "markup_ns", "records")],
                         ["no_counter", "", "1.0", "2.0", "3.0", "4.0", "5.0", "6.0", "1 2 3 4 5 6"])

    def test_xml_resolution_separates_lookup_from_validation_and_keeps_direct_helpers(self):
        names, values = "resolve_xml_names", "mpd_validate_dash_xml_value_utf8"
        prefix = ("a", "ordinary")
        key = (*prefix, "read")
        edges = [(*key, "document", names, 1), (*key, names, "split_qname", 4),
                 (*key, names, "contains_long_reference", 1), (*key, names, values, 1),
                 (*key, values, "next_scalar_utf8", 3), (*key, names, "resolve_prefix", 1)]
        fields = "fixture storage phase owner callee calls"
        corpus.save(self.out / "calls.csv", fields, edges)
        corpus.save(self.out / "xml-qnames.csv", "fixture storage phase caller calls input_bytes prefixed rejected",
                    [(*key, "resolve_dash_xml_names", 4, 17, 1, 0), (*key, "other", 2, 8, 0, 0)])
        corpus.save(self.out / "xml-references.csv",
                    "fixture storage phase caller calls input_bytes long checked checked_bytes",
                    [(*key, names, 3, 73, 1, 1, 71)])
        value_fields = "fixture storage phase owner calls input_bytes scalars entities invalid"
        corpus.save(self.out / "xml-values.csv", value_fields,
                    [(*key, values, 1, 71, 3, 1, 0), (*key, "other", 8, 45, 9, 0, 1)])
        rows = [(1, "snapshot", "resolve_xml_names > dash_xml_check_nesting", 2),
                (2, "snapshot", "split_qname > mpd_read_utf8_scalar", 1),
                (3, "snapshot", "contains_long_reference > mpd_find_either_byte", 3),
                (4, "snapshot", values + " > scan_value_utf8", 1),
                (5, "snapshot", "next_scalar_utf8 > read_reference", 4),
                (6, "snapshot", "next_scalar_utf8", 8),
                (7, "prepared", names + " > resolve_dash_xml_names > dash_element_kind > name_is", 1),
                (8, "snapshot", names + " > resolve_dash_xml_names > has_previous_attribute", 2)]
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary evidence path owner_pc samples estimated_ns",
                    [(i, *key, boundary, "instruction", path, str(i), n, n * 2) for i, boundary, path, n in rows])
        sites = [(2, "split_qname", 1, "resolve_dash_xml_names", names),
                 (3, "contains_long_reference", 3, "contains_reference", names),
                 (4, values, 1, names, names), (5, "next_scalar_utf8", 4, "scan_value_utf8", values)]
        corpus.save(self.out / "parser-callers.csv",
                    "record fixture storage phase boundary owner status address samples caller_function caller",
                    [(i, *key, "snapshot", owner, "direct", i, n, fn, parent) for i, owner, n, fn, parent in sites])
        prepared = {prefix: "read"}
        self.assertEqual(work.xml_resolution_costs(self.out, prepared),
                         {"names": {"matched": 9}, "values": {"matched": 5, "unsampled_groups": 1}})
        ns = {r["boundary"]: r for r in corpus.read(self.out / "xml-resolution-costs.csv")}
        vs = {r["boundary"]: r for r in corpus.read(self.out / "xml-value-costs.csv")}
        self.assertEqual([ns["snapshot"][k] for k in ("records", "names", "prefixed", "name_bytes", "prefix_lookups",
                          "reference_scans", "checked_bytes", "nesting_ns", "qname_ns", "reference_ns", "duplicate_ns")],
                         ["1 2 3 8", "4", "1", "17", "1", "3", "71", "4.0", "2.0", "6.0", "4.0"])
        self.assertEqual(ns["prepared"]["element_ns"], "2.0")
        self.assertEqual([vs["snapshot"][k] for k in ("records", "scalars", "entities", "entity_ns", "reader_ns")],
                         ["4 5", "3", "1", "8.0", "2.0"])
        self.assertEqual(vs["prepared"]["estimated_ns"], "")
        for i in range(5):
            corpus.save(self.out / "calls.csv", fields, edges[:i] + edges[i + 1:])
            with self.assertRaises(ValueError):
                work.xml_resolution_costs(self.out, prepared)
        corpus.save(self.out / "calls.csv", fields, edges)
        corpus.save(self.out / "xml-values.csv", value_fields, [(*key, values, 1, 68, 3, 1, 0)])
        with self.assertRaises(ValueError):
            work.xml_resolution_costs(self.out, prepared)

    def test_xml_resolution_handles_validation_without_a_resolver_and_unmatched_instructions(self):
        values = "mpd_validate_dash_xml_value_utf8"
        key = ("a", "ordinary", "read")
        for filename in ("xml-qnames", "xml-references", "parser-callers"):
            corpus.save(self.out / (filename + ".csv"), "fixture storage phase", [])
        corpus.save(self.out / "calls.csv", "fixture storage phase owner callee calls",
                    [(*key, "other", values, 1), (*key, values, "next_scalar_utf8", 1)])
        corpus.save(self.out / "xml-values.csv", "fixture storage phase owner calls input_bytes scalars entities invalid",
                    [(*key, values, 1, 4, 0, 0, 1)])
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary evidence path samples estimated_ns",
                    [(1, *key, "snapshot", "instruction", "resolve_xml_names > classify_uri", 2, 8),
                     (2, *key, "snapshot", "instruction", values + " > scan_value_utf8 > utf8_scalar_width", 3, 12)])
        self.assertEqual(work.xml_resolution_costs(self.out, {key[:2]: "prepared-phase"}),
                         {"names": {"no_counter": 2}, "values": {"matched": 3}})
        row, = corpus.read(self.out / "xml-resolution-costs.csv")
        self.assertEqual((row["calls"], row["namespace_ns"]), ("", "8.0"))
        row, = corpus.read(self.out / "xml-value-costs.csv")
        self.assertEqual((row["invalid"], row["scalar_ns"]), ("1", "12.0"))

    def test_utf8_costs_count_the_media_tail_once_and_filter_unrelated_inline_frames(self):
        prefix = ("a", "packed", "read")
        media = "media_utf8_valid"
        corpus.save(self.out / "calls.csv", "fixture storage phase function callee calls",
                    [(*prefix, "inspect_source_block", media, 2)])
        columns = "fixture storage phase owner function caller calls input_bytes blocks64 ascii_bytes lookahead_bytes tail_bytes"
        item = (*prefix, media, media, "inspect_source_block", 2, 198, 2, 128, 64, 70)
        corpus.save(self.out / "media-validation.csv", columns, [item])
        corpus.save(self.out / "utf8-validation.csv", "fixture storage phase owner calls input_bytes vector_loads "
                    "ascii_bytes prefix_bytes tail_bytes scalars scalar_bytes rejected remaining_bytes",
                    [(*prefix, media, 2, 70, 5, 64, 2, 1, 1, 3, 0, 0),
                     (*prefix, "scan_xml", 1, 3, 0, 0, 0, 1, 1, 2, 0, 0)])
        decoder = media + " > mpd_utf8_is_valid > mpd_utf8_valid"
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary evidence owner path samples estimated_ns",
                    [(1, *prefix, "snapshot", "instruction", media, media, 3, 15),
                     (2, *prefix, "snapshot", "instruction", media, decoder, 2, 10),
                     (3, *prefix, "prepared", "instruction", media, decoder + " > mpd_read_utf8_scalar", 1, 3),
                     (4, *prefix, "snapshot", "instruction", "scan_xml", "scan_xml > mpd_utf8_valid", 5, 11),
                     (5, *prefix, "snapshot", "instruction", "scan_xml", "scan_xml > read_name > mpd_read_utf8_scalar", 7, 23),
                     (6, *prefix, "snapshot", "instruction", "other", "other > mpd_utf8_valid", 1, 2)])
        prepared = {prefix[:2]: "read"}
        self.assertEqual(work.utf8_costs(self.out, prepared), {"matched": 11, "unsampled_groups": 1, "no_counter": 1})
        table = {(r["boundary"], r["reader"]): r for r in corpus.read(self.out / "utf8-costs.csv")}
        row = table["snapshot", media]
        self.assertEqual((row["calls"], row["input_bytes"], row["decoder_bytes"]), ("2", "198", "70"))
        self.assertEqual((row["wrapper_ns"], row["decoder_ns"], row["records"]), ("15.0", "10.0", "1 2"))
        self.assertEqual(table["prepared", media]["scalar_ns"], "3.0")
        self.assertEqual(table["snapshot", "scan_xml"]["records"], "4")
        self.assertEqual(table["snapshot", "other"]["input_bytes"], "")
        self.assertEqual(table["prepared", "scan_xml"]["estimated_ns"], "")
        for i, bad in ((5, "wrong_reader"), (6, 1), (7, 199), (8, 1), (9, 127), (10, 128), (11, 69)):
            changed = list(item)
            changed[i] = bad
            corpus.save(self.out / "media-validation.csv", columns, [changed])
            with self.subTest(field=i), self.assertRaises(ValueError):
                work.utf8_costs(self.out, prepared)

    def test_utf8_costs_reject_unaccounted_decoder_bytes(self):
        for file in ("calls.csv", "owners.csv", "media-validation.csv"):
            corpus.save(self.out / file, "fixture", [])
        fields = "fixture storage phase owner calls input_bytes vector_loads ascii_bytes prefix_bytes tail_bytes " \
            "scalars scalar_bytes rejected remaining_bytes"
        row = ("a", "ordinary", "size", "stream_master", 1, 7, 0, 0, 0, 2, 1, 2, 1, 3)
        corpus.save(self.out / "utf8-validation.csv", fields, [row])
        prepared = {("a", "ordinary"): "read"}
        self.assertEqual(work.utf8_costs(self.out, prepared), {"unsampled_groups": 1})
        for i, bad in ((3, "media_utf8_valid"), (4, 0), (5, 8), (9, -1), (10, 2), (12, 2), (13, 0)):
            changed = list(row)
            changed[i] = bad
            corpus.save(self.out / "utf8-validation.csv", fields, [changed])
            with self.subTest(field=i), self.assertRaises(ValueError):
                work.utf8_costs(self.out, prepared)

    def test_owner_units_require_the_original_boundary_and_sample_weight(self):
        names = "storage boundary workload phase evidence owner_module owner operation"
        scope = ("ordinary", "prepared", "parse", "read", "instruction", "driver", "run", "")
        corpus.save(self.out / "owners.csv", "record fixture " + names + " samples estimated_ns",
                    [(1, "a", *scope, 1, 0.125)])
        corpus.save(self.out / "owner-totals.csv", names + " samples estimated_ns", [(*scope, 1, 0.125)])
        paths = "fixture storage phase owner object records"
        corpus.save(self.out / "owner-paths.csv", paths, [])
        corpus.save(self.out / "prepared-owner-paths.csv", paths, [("a", "ordinary", "read", "run", "", 1)])
        corpus.save(self.out / "cost-coverage.csv", "fixture storage boundary phase owner status records",
                    [("a", *scope[:2], "read", "run", "outside", 1)])
        fields = "fixture storage boundary workload median_ns samples"
        row = ("a", *scope[:3], 0.125, 1)
        corpus.save(self.out / "timing.csv", fields, [row])
        self.assertEqual(work.owner_units(self.out), {"groups": 1, "split_groups": 0, "split_samples": 0})
        group, = corpus.read(self.out / "owner-units.csv")
        self.assertEqual((group["object"], group["units"], group["gap_ns"]), ("", "0", "0.125"))
        for bad in ([], [row, row], [("a", "ordinary", "snapshot", *row[3:])], [(*row[:-2], 0.126, 1)],
                    [(*row[:-2], 0.25, 2)], [(*row[:-1], 0)]):
            corpus.save(self.out / "timing.csv", fields, bad)
            with self.assertRaises(ValueError):
                work.owner_units(self.out)

    def test_owner_units_split_equal_names_without_double_counting_the_cost(self):
        scope = ("ordinary", "snapshot", "parse", "read", "instruction", "parser", "resolve", "")
        names = "storage boundary workload phase evidence owner_module owner operation"
        corpus.save(self.out / "owners.csv", "record fixture " + names + " samples estimated_ns",
                    [(1, "a", *scope, 1, 0.3333), (2, "a", *scope, 1, 0.3333),
                     (3, "a", *scope, 1, 0.3333), (4, "b", *scope, 1, 2)])
        corpus.save(self.out / "timing.csv", "fixture storage boundary workload median_ns samples",
                    [("a", *scope[:3], 1, 3), ("b", *scope[:3], 2, 1)])
        links = "fixture storage phase owner object records"
        left = ("a", "ordinary", "read", "resolve", "parser.o", "1 3")
        right = ("a", "ordinary", "read", "resolve", "url.o", "2")
        other = ("b", *left[1:-1], "4")
        corpus.save(self.out / "owner-paths.csv", links, [left, right, other])
        corpus.save(self.out / "prepared-owner-paths.csv", links, [])
        coverage = "fixture storage boundary phase owner status records"
        entries = [("a", *scope[:2], "read", "resolve", "single", "1 2"),
                   ("a", *scope[:2], "read", "resolve", "shared", "3"),
                   ("b", *scope[:2], "read", "resolve", "unmatched", "4")]
        corpus.save(self.out / "cost-coverage.csv", coverage, entries)
        summary = names + " samples estimated_ns"
        total = (*scope, 4, 3)
        corpus.save(self.out / "owner-totals.csv", summary, [total])
        self.assertEqual(work.owner_units(self.out), {"groups": 2, "split_groups": 1, "split_samples": 4})
        parser, url = corpus.read(self.out / "owner-units.csv")
        keys = "object units fixtures samples single shared outside unmatched estimated_ns gap_ns records".split()
        self.assertEqual([parser[k] for k in keys],
                         ["parser.o", "2", "2", "3", "1", "1", "0", "1", "2.6667", "2.0", "1 3 4"])
        self.assertEqual([url[k] for k in keys],
                         ["url.o", "2", "1", "1", "1", "0", "0", "0", "0.3333", "0.0", "2"])
        for bad in ([left, right], [left, right, other, left], [left, (*right[:-1], "3"), other],
                    [left, ("b", *right[1:]), other]):
            corpus.save(self.out / "owner-paths.csv", links, bad)
            with self.assertRaises(ValueError):
                work.owner_units(self.out)
        corpus.save(self.out / "owner-paths.csv", links, [left, right, other])
        for bad in (entries[:-1], [*entries, entries[0]], [(*entries[0][:-2], "unknown", "1 2"), *entries[1:]]):
            corpus.save(self.out / "cost-coverage.csv", coverage, bad)
            with self.assertRaises(ValueError):
                work.owner_units(self.out)
        corpus.save(self.out / "cost-coverage.csv", coverage, entries)
        for bad in ([], [total, total], [(*scope, 3, 3)], [(*scope, 4, 2.9999)]):
            corpus.save(self.out / "owner-totals.csv", summary, bad)
            with self.assertRaises(ValueError):
                work.owner_units(self.out)

    def test_cost_gaps_expose_possible_jumps_and_transfer_sites_without_changing_coverage(self):
        key = ("a", "ordinary", "snapshot", "read")
        corpus.save(self.out / "owners.csv", "record fixture storage boundary phase evidence owner operation "
                    "context_function context_site path samples estimated_ns",
                    [(1, *key, "instruction", "equal", "", "equal", "e:1", "equal", 4, 8),
                     (2, *key, "transfer_call", "copy", "memcpy", "copy", "c:5", "copy", 2, 5),
                     (3, *key, "transfer_call", "resolve", "memcpy", "resolve", "c:9", "resolve", 1, 2),
                     (4, *key, "instruction", "read", "", "read", "d:2", "read", 1, 3)])
        corpus.save(self.out / "cost-coverage.csv", "fixture storage boundary phase owner status no_caller "
                    "no_counter samples estimated_ns records",
                    [(*key, "equal", "unmatched", "equality", "", 4, 8, 1),
                     (*key, "copy", "unmatched", "", "transfer", 2, 5, 2),
                     (*key, "resolve", "unmatched", "", "transfer", 1, 2, 3),
                     (*key, "read", "outside", "", "", 1, 3, 4)])
        links = "fixture storage phase owner object status counted_path records"
        scope = ("a", "ordinary", "read")
        corpus.save(self.out / "owner-paths.csv", links, [(*scope, f, "parser.o", "multiple_paths", "", i)
                    for i, f in enumerate(("equal", "copy", "resolve", "read"), 1)])
        corpus.save(self.out / "prepared-owner-paths.csv", links, [])
        corpus.save(self.out / "parser-callers.csv", "record owner status caller compatible_path source_path samples",
                    [(1, "equal", "unverified", "", "", "", 4),
                     (4, "read", "direct", "load", "", "load > parse > read", 1)])
        corpus.save(self.out / "parser-site-paths.csv", "record", [])
        jumps = "record sampled status compatible_path samples"
        jump = (1, "equal", "single", "commit > compare > equal", 4)
        corpus.save(self.out / "parser-jumps.csv", jumps, [jump])
        transfers = "fixture storage phase owner function site caller call_site operation pc"
        first = (*scope, "measure", "copy", "c:5", "measure", "m:8", "memcpy", "a1")
        second = (*scope, "resolve", "write", "", "resolve", "c:9", "memcpy", "b2")
        wrong = [("a", "packed", *first[2:]), (*scope, *first[3:-2], "memmove", "b3")]
        corpus.save(self.out / "transfers.csv", transfers, [first, second, *wrong])
        expected = {"outside": 1, "unmatched": 7}
        self.assertEqual(work.cost_gaps(self.out), expected)
        rows = corpus.read(self.out / "cost-gaps.csv")
        self.assertEqual([r["record"] for r in rows], ["1", "2", "4", "3"])
        self.assertEqual({r["object"] for r in rows}, {"parser.o"})
        self.assertEqual((rows[0]["caller"], rows[0]["path_evidence"], rows[0]["counted_path"]),
                         ("", "jump", "commit > compare > equal"))
        self.assertEqual((rows[2]["caller"], rows[2]["path_evidence"]), ("load", "direct_source"))
        self.assertEqual((rows[1]["transfer_hint"], rows[1]["counter_owner"], rows[1]["counter_pc"]),
                         ("other_owner", "measure", "a1"))
        self.assertEqual((rows[3]["transfer_hint"], rows[3]["counter_pc"]), ("enclosing_site", "b2"))
        corpus.save(self.out / "transfers.csv", transfers, [first, (*first[:-1], "a2")])
        self.assertEqual(work.cost_gaps(self.out), expected)
        row = corpus.read(self.out / "cost-gaps.csv")[1]
        self.assertEqual((row["transfer_hint"], row["counter_pc"]), ("ambiguous", ""))
        for bad in ([jump, jump], [(*jump[:-1], 5)], [(1, "copy", *jump[2:])]):
            corpus.save(self.out / "parser-jumps.csv", jumps, bad)
            with self.assertRaises(ValueError):
                work.cost_gaps(self.out)

    def test_cost_coverage_keeps_shared_and_unmatched_samples_once(self):
        prefix = ("a", "packed", "snapshot", "size")
        corpus.save(self.out / "owners.csv", "record fixture storage boundary phase evidence owner_module owner "
                    "operation samples estimated_ns", [(1, *prefix, "instruction", "lib", "reader", "", 4, 0.3),
                    (2, *prefix, "instruction", "lib", "reader", "", 2, 0.1),
                    (3, *prefix, "instruction", "lib", "reader", "", 1, 0.2),
                    (4, *prefix, "transfer_call", "driver", "other", "memcpy", 6, 1.0),
                    (5, "a", "packed", "prepared", "read", "instruction", "lib", "reader", "", 7, 2.0)])
        views = {"hls-media": [(*prefix, "matched", 7, 0.6, "1 2 3")],
                 "hls-url": [(*prefix, "matched", 4, 0.3, "1"), (*prefix, "no_caller", 3, 0.3, "2 3")],
                 "delimiter": [(*prefix, "unsampled", 0, "", ""),
                               ("a", "packed", "prepared", "read", "no_counter", 7, 2, "5")]}
        for name in work.COST_VIEWS:
            corpus.save(self.out / (name + "-costs.csv"), "fixture storage boundary phase status samples "
                        "estimated_ns records", views.get(name, []))
        self.assertEqual(work.cost_coverage(self.out), {"shared": 4, "single": 3, "unmatched": 7, "outside": 6})
        report = {r["status"]: r for r in corpus.read(self.out / "cost-coverage.csv")}
        self.assertEqual(report["shared"]["matched"].split(), ["hls-media", "hls-url"])
        self.assertEqual(report["outside"]["operation"], "memcpy")
        self.assertEqual(report["unmatched"]["no_counter"], "delimiter")
        self.assertEqual((report["single"]["records"], report["single"]["no_caller"]), ("2 3", "hls-url"))
        self.assertAlmostEqual(sum(float(r["estimated_ns"]) for r in report.values()), 3.6)

    def test_cost_coverage_rejects_repeated_misplaced_and_missing_records(self):
        key = ("a", "ordinary", "snapshot", "read")
        columns = "fixture storage boundary phase status samples estimated_ns records"
        corpus.save(self.out / "owners.csv", "record fixture storage boundary phase evidence owner_module owner "
                    "operation samples estimated_ns", [(1, *key, "instruction", "lib", "f", "", 2, 3.25),
                    (2, *key, "driver_call", "driver", "g", "", 2, 3.25)])
        for view in work.COST_VIEWS:
            corpus.save(self.out / (view + "-costs.csv"), columns, [])
        row = (*key, "matched", 2, 3.25, "1")
        for bad in ([row, row], [(*key, "matched", 4, 6.5, "1 1")], [(*key, "matched", 2, 3.25, "3")],
                    [(*key, "matched", 2, 3.25, "2")], [(*key, "matched", 1, 3.25, "1")],
                    [(*key, "matched", 2, 5, "1")], [(*key, "unknown", 2, 3.25, "1")],
                    [(*key, "unsampled", 2, 3.25, "1")], [(*key, "matched", 0, "", "")],
                    [("a", "ordinary", "prepared", "read", "matched", 2, 3.25, "1")]):
            corpus.save(self.out / "delimiter-costs.csv", columns, bad)
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                work.cost_coverage(self.out)

    def test_media_costs_keep_distinct_sizing_paths_and_verify_duration_and_row_counts(self):
        prefix = ("a", "packed")
        key, live = (*prefix, "size"), (*prefix, "read")
        measure, playback = "measure_media_events", "read_events"
        first, second = "parts > " + measure, "fallback > " + measure
        read = "stream > " + playback
        calls = [(*key, 1, "parts", measure, 2, first), (*key, 2, "fallback", measure, 3, second),
                 (*key, 3, measure, "measure_run", 2, first + " > measure_run"),
                 (*key, 4, measure, "measure_run", 1, second + " > measure_run"),
                 (*live, 5, "stream", playback, 1, read), (*live, 6, "stream", playback, 2, read),
                 (*live, 7, playback, "append_compact_row", 2, read + " > append_compact_row"),
                 (*live, 8, playback, "read_extinf_fraction", 1, read + " > read_extinf_fraction")]
        fields = "fixture storage phase id owner callee calls path"
        corpus.save(self.out / "calls.csv", fields, calls)
        corpus.save(self.out / "hls-run-sizing.csv", "fixture storage phase owner segment part segment_bytes part_bytes path",
                    [(*key, measure, 2, 0, 60, 0, first + " > measure_run"),
                     (*key, measure, 0, 1, 0, 13, second + " > measure_run")])
        corpus.save(self.out / "hls-live-rows.csv", "fixture storage phase owner kind rows uri_bytes path",
                    [(*live, playback, "segment", 1, 14, read), (*live, playback, "part", 1, 8, read)])
        corpus.save(self.out / "hls-durations.csv", "fixture storage phase owner calls digit input_bytes path",
                    [(*live, playback, 2, 1, 11, read)])
        data = [(1, *key, "snapshot", "measure_media_events > measure_part_run", "10", 2, 5),
                (2, *key, "snapshot", "measure_media_events > measure_row_url > probe", "11", 1, 7),
                (3, *live, "snapshot", "append_compact_row", "12", 1, 8),
                (4, *live, "prepared", "read_events > append_segment", "13", 3, 5),
                (5, *live, "prepared", "read_events > read_extinf", "14", 1, 2),
                (6, *live, "prepared", "other > append_part", "15", 9, 8)]
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary path owner_pc samples estimated_ns evidence",
                    [(*r, "instruction") for r in data])
        corpus.save(self.out / "parser-callers.csv",
                    "record fixture storage phase boundary owner status address samples caller_function caller",
                    [(3, *live, "snapshot", "append_compact_row", "direct", "12", 1, "append_segment", playback)])
        prepared = {prefix: "read"}
        self.assertEqual(work.hls_media_costs(self.out, prepared), {"matched": 8})
        paths = {r["path"]: r for r in corpus.read(self.out / "hls-media-paths.csv")}
        self.assertEqual(set(paths), {first, second, read})
        self.assertEqual([paths[read][k] for k in ("calls", "segments", "parts", "extinf", "extinf_bytes", "call_ids")],
                         ["3", "1", "1", "2", "11", "5 6"])
        self.assertEqual((paths[first]["segments"], paths[second]["parts"]), ("2", "1"))
        rows = corpus.read(self.out / "hls-media-costs.csv")
        self.assertEqual(len(rows), 3)
        size, = (r for r in rows if r["phase"] == "size")
        self.assertEqual([size[k] for k in ("paths", "calls", "segment_bytes", "part_bytes", "run_ns", "url_ns")],
                         ["2", "5", "60", "13", "5.0", "7.0"])
        snapshot, = (r for r in rows if r["boundary"] == "snapshot" and r["phase"] == "read")
        self.assertEqual((snapshot["records"], snapshot["store_ns"]), ("3", "8.0"))
        timed, = (r for r in rows if r["boundary"] == "prepared")
        self.assertEqual((timed["records"], timed["segment_ns"], timed["duration_ns"]), ("4 5", "5.0", "2.0"))
        for i in (0, 1, 2, 3, 6, 7):
            corpus.save(self.out / "calls.csv", fields, calls[:i] + calls[i+1:])
            with self.assertRaises(ValueError):
                work.hls_media_costs(self.out, prepared)
        corpus.save(self.out / "calls.csv", fields, calls + calls[:1])
        with self.assertRaises(ValueError):
            work.hls_media_costs(self.out, prepared)
        corpus.save(self.out / "calls.csv", fields, calls)
        for owner, path in ((playback, first + " > measure_run"), (measure, first), (measure, read + " > measure_run")):
            corpus.save(self.out / "hls-run-sizing.csv", "fixture storage phase owner segment part segment_bytes part_bytes path",
                        [(*key, owner, 2, 0, 60, 0, path), (*key, measure, 0, 1, 0, 13, second + " > measure_run")])
            with self.assertRaises(ValueError):
                work.hls_media_costs(self.out, prepared)

    def test_media_costs_leave_missing_samples_and_missing_counts_separate(self):
        for table in ("hls-run-sizing", "hls-live-rows", "hls-durations", "parser-callers"):
            corpus.save(self.out / (table + ".csv"), "fixture storage phase", [])
        prefix = ("a", "ordinary")
        corpus.save(self.out / "calls.csv", "fixture storage phase id owner callee calls path",
                    [(*prefix, "size", 1, "size", "measure_media_events", 1, "size > measure_media_events")])
        paths = ("read_events > read_auxiliary > append_part", "read_events > read_key",
                 "read_events > read_map", "read_events > read_range", "read_events")
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary path samples estimated_ns evidence",
                    [(i, *prefix, "read", "prepared", path, 1, i, "instruction") for i, path in enumerate(paths, 1)])
        self.assertEqual(work.hls_media_costs(self.out, {prefix: "read"}), {"unsampled_groups": 1, "no_counter": 5})
        rows = corpus.read(self.out / "hls-media-costs.csv")
        item, = (r for r in rows if r["status"] == "no_counter")
        self.assertEqual([item[k] for k in ("calls", "part_ns", "key_ns", "map_ns", "range_ns", "reader_ns")],
                         ["", "1.0", "2.0", "3.0", "4.0", "5.0"])
        empty, = (r for r in rows if r["status"] == "unsampled")
        self.assertEqual((empty["calls"], empty["samples"], empty["estimated_ns"]), ("1", "0", ""))

    def test_event_costs_match_lines_to_tag_dispatch_and_keep_unsampled_readers(self):
        prefix = ("a", "ordinary")
        media, master = "mpd_hls_read_media_event_batch", "mpd_hls_read_master_event_batch"
        line = "mpd_hls_read_media_event_line"
        corpus.save(self.out / "calls.csv", "fixture storage phase owner callee calls",
                    [(*prefix, "size", "size_media", media, 2), (*prefix, "size", media, "tag_kind", 2),
                     (*prefix, "size", "stream", master, 1), (*prefix, "read", "expand", line, 1)])
        bodies = [(*prefix, "size", media, 4, 33, 3, 32, 1), (*prefix, "read", line, 1, 4, 1, 4, 0)]
        loads = (4, 1, 3, 0, 0, 0, 0, 0, 3, 0, 5, 53, 16, 0)
        corpus.save(self.out / "hls-lines.csv", "fixture storage phase owner lines body_bytes kept kept_bytes trim " +
                    " ".join(work.HLS_LF_FIELDS), [(*bodies[0], *loads), (*bodies[1], *(0 for _ in loads))])
        tags = [(*prefix, "size", media, 2, 20, 1), (*prefix, "read", "unrelated", 5, 40, 4)]
        tag_fields = "fixture storage phase owner calls input_bytes extinf"
        corpus.save(self.out / "hls-tags.csv", tag_fields, tags)
        fields = "record fixture storage phase boundary evidence path owner_pc samples estimated_ns"
        data = [(1, *prefix, "size", "snapshot", "instruction", f"{media} > mpd_hls_next_line_utf8 > mpd_find_either_byte", "0x12", 3, 14),
                (2, *prefix, "size", "snapshot", "instruction", "tag_kind > mpd_match_ascii_prefix", "0x13", 2, 9),
                (3, *prefix, "size", "snapshot", "instruction", f"{media} > classify_media_line", "0x14", 1, 3),
                (4, *prefix, "read", "prepared", "instruction", f"{line} > mpd_hls_trim_line_utf8", "0x15", 2, 6),
                (5, *prefix, "read", "snapshot", "driver_call", line, "0x16", 4, 8),
                (6, *prefix, "size", "snapshot", "instruction", "tag_kind", "0x17", 4, 9),
                (7, *prefix, "read", "snapshot", "instruction", "other > mpd_find_either_byte", "0x18", 1, 2)]
        corpus.save(self.out / "owners.csv", fields, data)
        columns = "record fixture storage phase boundary owner status address samples caller_function caller"
        sites = [(2, *prefix, "size", "snapshot", "tag_kind", "direct", "13", 2, "classify_event", media),
                 (6, *prefix, "size", "snapshot", "tag_kind", "direct", "17", 4, "classify_event", "scan_events")]
        corpus.save(self.out / "parser-callers.csv", columns, sites)
        result = work.hls_event_costs(self.out, {prefix: "read"})
        self.assertEqual(result, {"matched": 8, "unsampled_groups": 2})
        rows = corpus.read(self.out / "hls-event-costs.csv")
        self.assertEqual(len(rows), 4)
        row, = [r for r in rows if r["reader"] == media]
        self.assertEqual([row[k] for k in ("calls", "lines", "kept", "tags", "uris", "uri_bytes")],
                         ["2", "4", "3", "2", "1", "12"])
        self.assertEqual((row["lf_one"], row["lf_vector_loads"], row["lf_lookahead_bytes"]), ("3", "3", "16"))
        self.assertEqual([row[k] for k in ("delimiter_samples", "tag_samples", "classify_samples", "records")],
                         ["3", "2", "1", "1 2 3"])
        self.assertEqual([row[k] for k in ("delimiter_ns", "tag_ns", "classify_ns", "estimated_ns")],
                         ["14.0", "9.0", "3.0", "26.0"])
        self.assertTrue(all(not r["estimated_ns"] for r in rows if r["status"] == "unsampled"))
        row, = [r for r in rows if r["boundary"] == "prepared"]
        self.assertEqual((row["reader"], row["trim_samples"], row["tags"]), (line, "2", "0"))
        for bad in [[], [(*tags[0][:4], 2, 34, 1)], [(*tags[0][:4], 2, 20, 3)], [(*tags[0][:4], 2, 32, 1)]]:
            corpus.save(self.out / "hls-tags.csv", tag_fields, bad)
            with self.assertRaises(ValueError):
                work.hls_event_costs(self.out, {prefix: "read"})
        corpus.save(self.out / "hls-tags.csv", tag_fields, tags)
        for bad in [[*sites, sites[0]], [(*sites[0][:7], "99", *sites[0][8:])], [(8, *sites[0][1:])]]:
            corpus.save(self.out / "parser-callers.csv", columns, bad)
            with self.assertRaises(ValueError):
                work.hls_event_costs(self.out, {prefix: "read"})

    def test_event_costs_leave_unmeasured_inline_readers_visible(self):
        prefix = ("a", "ordinary")
        media = "mpd_hls_read_media_event_batch"
        for name in ("calls", "hls-lines", "hls-tags", "parser-callers"):
            corpus.save(self.out / (name + ".csv"), "fixture storage phase", [])
        fields = "record fixture storage phase boundary evidence path owner_pc samples estimated_ns"
        data = [(1, *prefix, "size", "snapshot", "instruction", f"size_media > {media} > mpd_hls_next_line_utf8",
                 "0x12", 3, 14), (2, *prefix, "size", "snapshot", "instruction", media, "0x13", 2, 4)]
        corpus.save(self.out / "owners.csv", fields, data)
        self.assertEqual(work.hls_event_costs(self.out, {prefix: "read"}), {"no_counter": 5})
        row, = corpus.read(self.out / "hls-event-costs.csv")
        self.assertEqual([row[k] for k in ("calls", "uris", "status", "line_samples", "reader_samples", "records")],
                         ["", "", "no_counter", "3", "2", "1 2"])

    def test_attribute_counters_include_inline_reads_and_verify_outlined_calls(self):
        prefix = ("a", "ordinary", "read")
        lexer, caller = "mpd_hls_next_attribute", "read_part"
        path = f"media > {caller} > {lexer}"
        samples = [("input", 4, 17), ("accepted", 2, 10), ("name", 2, 3), ("value", 2, 4), ("rest", 2, 4),
                   ("miss", 1, 3), ("empty", 1, 0)]
        header = "fixture storage phase owner function caller operation count bytes path"
        calls = [(*prefix, lexer, lexer, caller, "lexer." + op, n, size, path) for op, n, size in samples]
        inline = [(*prefix, "master", "mpd_hls_next_attribute_with_key", "master", "lexer." + op, n, size, "master")
                  for op, n, size in samples]
        corpus.save(self.out / "work.csv", header, calls + inline)
        corpus.save(self.out / "calls.csv", "fixture storage phase callee calls path", [(*prefix, lexer, 4, path)])
        self.assertEqual(work.summarize(self.out)["hls_attribute_reads"], 8)
        rows = {r["owner"]: r for r in corpus.read(self.out / "hls-attributes.csv")}
        self.assertEqual(rows["master"]["outlined"], "0")
        self.assertEqual([rows[caller][k] for k in ("calls", "outlined", "accepted", "empty", "miss", "consumed_bytes",
                                                   "name_bytes", "value_bytes", "path")],
                         ["4", "4", "2", "1", "1", "13", "3", "4", "media > read_part"])
        for bad in [inline, calls[1:], calls[:-1], calls + [calls[2]], calls + [calls[4]],
                    [(*calls[0][:-2], 16, path), *calls[1:]], [*calls[:-1], (*calls[-1][:-2], 1, path)]]:
            corpus.save(self.out / "work.csv", header, bad)
            with self.assertRaises(ValueError):
                work.summarize(self.out)

    def test_snapshot_tags_reconcile_part_shortcuts_delimiters_and_deferred_skip(self):
        scope = ("a", "ordinary", "read")
        entry = "hls_read_snapshot_with_decimal"
        reader = "read_snapshot"
        path = f"driver > {entry} > {reader}"
        key = (*scope, "2", path)
        events = Counter(media=6, media_bytes=70, unrelated=1, unrelated_bytes=4, unknown=1, unknown_bytes=1,
                         bare=1, bare_bytes=14, deferred=1, deferred_bytes=1, part=1, part_bytes=3, skip=1, skip_bytes=2,
                         header=4, header_bytes=45, caller=entry)
        searches = Counter(search=4, search_bytes=23, first=3, first_bytes=12, miss=1, miss_bytes=7)
        calls = {key: (entry, entry, 6)}
        children = {key: Counter(part=1, skip=1)}

        def report(c=events, scans=searches, parents=calls, reads=children):
            return work.hls_snapshot_tags(self.out, {key: c.copy()}, parents, reads, {key: scans})

        self.assertEqual(report()["hls_snapshot_tags"], 6)
        row, = corpus.read(self.out / "hls-snapshot-tags.csv")
        self.assertEqual([row[k] for k in ("input_bytes", "searches", "part", "part_bytes", "skip", "deferred",
                                           "header_bytes", "value_bytes", "path")],
                         ["70", "4", "1", "3", "1", "1", "45", "7", path])
        for field in events:
            with self.subTest(field=field), self.assertRaises(ValueError):
                copy = events.copy()
                copy[field] = "other" if field == "caller" else copy[field] + 1
                report(copy)
        for field in searches:
            with self.subTest(search=field), self.assertRaises(ValueError):
                report(scans=searches + Counter({field: 1}))
        for changes in (dict(parents={}), dict(parents={key: ("dash", "dash", 6)}),
                        dict(reads={}), dict(reads={key: Counter(part=1, skip=2)})):
            with self.assertRaises(ValueError):
                report(**changes)

    def test_snapshot_calls_and_samples_exclude_the_dash_function_with_the_same_name(self):
        scope = ("a", "ordinary", "read")
        entry = "hls_read_snapshot_with_decimal"
        dash = "mpd_dash_read_snapshot_utf8"
        reader = "read_snapshot"
        path = f"driver > {entry} > {reader}"
        corpus.save(self.out / "calls.csv", "fixture storage phase owner function callee calls id path",
                    [(*scope, entry, entry, reader, 2, 1, path),
                     (*scope, dash, dash, reader, 5, 2, f"driver > {dash} > {reader}")])
        corpus.save(self.out / "work.csv", "fixture storage phase owner function caller parent_id path operation "
                    "count bytes", [(*scope, reader, reader, entry, 1, path, op, 2, 13)
                                    for op in ("snapshot.media", "snapshot.unrelated")])
        self.assertEqual(work.summarize(self.out)["hls_snapshot_tags"], 2)
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary evidence path samples estimated_ns "
                    "owner_pc owner", [(1, *scope, "snapshot", "instruction", reader + " > read_tag", 4, 12, "0x11", reader),
                                       (2, *scope, "snapshot", "instruction", reader, 8, 24, "0x22", reader),
                                       (3, *scope, "prepared", "instruction", entry + " > read_snapshot > "
                                        "mpd_bytes_equal_short", 2, 7, "0x33", entry)])
        unit = "hls-c/hls-snapshot.c.o"
        other = "dash-c/dash-live.c.o"
        for prefix, rows in [("", [(1, reader, unit), (2, reader, other)]), ("prepared-", [(3, entry, unit)])]:
            corpus.save(self.out / (prefix + "owner-paths.csv"), "fixture storage phase records owner object",
                        [(*scope, *row) for row in rows])
        def save_sites(obj):
            corpus.save(self.out / "parser-callers.csv", "record fixture storage phase boundary owner status address "
                        "samples caller_function caller caller_object",
                        [(1, *scope, "snapshot", reader, "direct", "11", 4, entry, entry, obj),
                         (2, *scope, "snapshot", reader, "direct", "22", 8, dash, dash, other)])
        save_sites(unit)
        self.assertEqual(work.hls_snapshot_costs(self.out, {scope[:2]: "read"}), dict(matched=6))
        prepared, snapshot = corpus.read(self.out / "hls-snapshot-costs.csv")
        self.assertEqual((prepared["records"], snapshot["records"], snapshot["tag_samples"]), ("3", "1", "4"))
        self.assertEqual(prepared["prefix_samples"], "2")
        save_sites(other)
        with self.assertRaises(ValueError):
            work.hls_snapshot_costs(self.out, {scope[:2]: "read"})

    def test_part_costs_reconcile_leading_pairs_and_complete_attribute_walks(self):
        scope = ("a", "packed", "read")
        reader, lexer = "read_part", "mpd_hls_next_attribute"
        path = f"read_snapshot > {reader}"
        header = "fixture storage phase owner function caller operation count bytes path"
        events = [(*scope, reader, reader, "read_snapshot", "fields." + op, n, size, path) for op, n, size in
                  [("input", 3, 64), ("full", 1, 28), ("partial", 1, 26), ("fallback", 1, 0), ("rest", 3, 10)]]
        records = [(*scope, lexer, lexer, reader, "lexer." + op, n, size, f"{path} > {lexer}") for op, n, size in
                   [("input", 4, 10), ("accepted", 1, 7), ("name", 1, 3), ("value", 1, 3), ("rest", 1, 0),
                    ("empty", 2, 0), ("miss", 1, 3)]]
        corpus.save(self.out / "work.csv", header, events + records)
        corpus.save(self.out / "calls.csv", "fixture storage phase callee calls path",
                    [(*scope, reader, 3, path), (*scope, lexer, 4, f"{path} > {lexer}")])
        self.assertEqual(work.summarize(self.out)["hls_part_fields"], 3)
        corpus.save(self.out / "parser-callers.csv",
                    "record fixture storage phase boundary owner status address samples caller_function caller",
                    [(2, *scope, "snapshot", lexer, "direct", "12", 3, reader, reader)])
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary evidence path owner_pc samples estimated_ns",
                    [(1, *scope, "snapshot", "instruction", f"{reader} > read_part_leading_fields", "0x11", 1, 2),
                     (2, *scope, "snapshot", "instruction", f"{lexer} > mpd_hls_attribute_key", "0x12", 3, 8),
                     (3, *scope, "snapshot", "instruction", "read_snapshot", "0x13", 8, 24)])
        self.assertEqual(work.hls_part_costs(self.out, {scope[:2]: "visit"}), {"matched": 4})
        row, = corpus.read(self.out / "hls-part-costs.csv")
        self.assertEqual([row[k] for k in ("calls", "full", "partial", "fallback", "rest_bytes", "lexer_calls",
                                           "empty", "miss", "leading_ns", "attribute_ns", "records")],
                         ["3", "1", "1", "1", "10", "4", "2", "1", "2.0", "8.0", "1 2"])
        for bad in [[], events[1:], events[:-1], [(*events[0][:-2], 65, path), *events[1:-1],
                                                   (*events[-1][:-2], 11, path)]]:
            corpus.save(self.out / "work.csv", header, bad + records)
            with self.assertRaises(ValueError):
                work.summarize(self.out)

    def test_append_costs_reconcile_committed_segments_and_parts_with_metadata(self):
        scope = ("a", "packed", "read")
        append = "hls_compact_append"
        corpus.save(self.out / "hls-live-rows.csv", "fixture storage phase kind commit",
                    [(*scope, "part", 3), (*scope, "segment", 8), ("a", "packed", "visit", "segment", 0)])
        fields = "fixture storage phase owner rows first duration checks segment part same_segment same_part"
        data = [(*scope, append, 11, 2, 1, 8, 6, 2, 4, 1), (*scope, "measure_run", 2, 1, 0, 1, 0, 1, 0, 1)]
        corpus.save(self.out / "hls-run-metadata.csv", fields, data)
        corpus.save(self.out / "parser-callers.csv",
                    "record fixture storage phase boundary owner status address samples caller_function caller",
                    [(3, *scope, "snapshot", "mpd_bytes_equal_long", "direct", "13", 2, "mpd_bytes_equal", append)])
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary evidence path owner_pc samples estimated_ns",
                    [(1, *scope, "snapshot", "instruction", f"{append} > hls_compact_metadata_matches", "0x11", 1, 2),
                     (2, *scope, "snapshot", "instruction", f"{append} > hls_compact_extend_geometry", "0x12", 3, 5),
                     (3, *scope, "snapshot", "instruction", "mpd_bytes_equal_long", "0x13", 2, 4),
                     (4, *scope, "prepared", "instruction", "measure_run > hls_compact_metadata_matches", "0x14", 1, 3)])
        prepared = {scope[:2]: "read"}
        self.assertEqual(work.hls_append_costs(self.out, prepared), dict(matched=6, unsampled_groups=1))
        empty, row = corpus.read(self.out / "hls-append-costs.csv")
        self.assertEqual((empty["boundary"], empty["samples"]), ("prepared", "0"))
        self.assertEqual([row[k] for k in ("calls", "segments", "parts", "checks", "geometry_attempts",
                          "metadata_ns", "geometry_ns", "url_ns", "records")],
                         ["11", "8", "3", "8", "5", "2.0", "5.0", "4.0", "1 2 3"])
        for bad in ([], [(*data[0][:8], 4, 4, 4, 1)], [(*data[0][:-1], 3)], [data[0], data[0]]):
            corpus.save(self.out / "hls-run-metadata.csv", fields, bad)
            with self.assertRaises(ValueError):
                work.hls_append_costs(self.out, prepared)

    def test_cache_costs_check_callers_and_keep_the_long_comparison_tail_with_its_reader(self):
        scope = ("a", "ordinary", "read")
        reader, compare = "find_url_reference", "mpd_bytes_equal_long"
        fields = "fixture storage phase function callee calls"
        calls = [(*scope, "measure_row_url", reader, 3), (*scope, "resolve", reader, 1)]
        corpus.save(self.out / "calls.csv", fields, calls)
        corpus.save(self.out / "url-cache.csv", "fixture storage phase owner caller lookups hits misses probes "
                    "length_skips pointer_hits comparisons short long input_bytes different common_prefix_bytes",
                    [(*scope, reader, "measure_row_url", 3, 1, 2, 5, 1, 1, 3, 1, 2, 56, 3, 18),
                     (*scope, reader, "resolve", 1, 0, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0)])
        equality = "fixture storage phase owner calls input_bytes loaded_bytes overlap_bytes unused_bytes"
        data = [(*scope, reader, 2, 48, 41, 1, 8), (*scope, "other", 4, 64, 64, 0, 0)]
        corpus.save(self.out / "byte-equality.csv", equality, data)
        corpus.save(self.out / "parser-callers.csv",
                    "record fixture storage phase boundary owner status address samples caller_function caller",
                    [(2, *scope, "snapshot", compare, "direct", "12", 3, "mpd_bytes_equal", reader),
                     (3, *scope, "snapshot", compare, "direct", "13", 8, "mpd_bytes_equal", "other")])
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary evidence path owner_pc samples estimated_ns",
                    [(1, *scope, "snapshot", "instruction", reader, "0x11", 1, 2),
                     (2, *scope, "snapshot", "instruction", f"{compare} > mpd_bytes_equal_short", "0x12", 3, 8),
                     (3, *scope, "snapshot", "instruction", compare, "0x13", 8, 24),
                     (4, *scope, "prepared", "instruction", f"{reader} > mpd_bytes_equal_short", "0x14", 1, 3)])
        prepared = {scope[:2]: "read"}
        self.assertEqual(work.url_cache_costs(self.out, prepared), {"matched": 5})
        ready, row = corpus.read(self.out / "url-cache-costs.csv")
        self.assertEqual([row[k] for k in ("calls", "probes", "comparisons", "long", "long_loaded_bytes",
                          "long_overlap_bytes", "long_unused_bytes", "long_ns", "reader_ns", "records")],
                         ["4", "6", "3", "2", "41", "1", "8", "8.0", "2.0", "1 2"])
        self.assertEqual((ready["short_ns"], ready["long_ns"], ready["records"]), ("3.0", "", "4"))
        for bad in ([], data * 2, [(*scope, reader, 2, 39, 39, 0, 0)], [(*scope, reader, 2, 48, 41, 0, 8)]):
            corpus.save(self.out / "byte-equality.csv", equality, bad)
            with self.assertRaises(ValueError):
                work.url_cache_costs(self.out, prepared)
        corpus.save(self.out / "byte-equality.csv", equality, data)
        corpus.save(self.out / "calls.csv", fields, [(*scope, "resolve", reader, 4)])
        with self.assertRaises(ValueError):
            work.url_cache_costs(self.out, prepared)

    def test_url_costs_separate_first_reference_and_shared_tail_in_one_phase(self):
        scope = ("a", "ordinary", "read")
        first, rest = "mpd_url_resolve_first_from_base_shared", "mpd_url_resolve_from_base_shared"
        scan, source = "mpd_url_flat_relative_tail_scan", "resolve_from_base_shared"
        events = []
        calls = []
        for reader, count, reason in [(first, 1, "query"), (rest, 3, "slash")]:
            path = f"master > {reader} > {scan}"
            calls.extend([(*scope, "master", reader, count), (*scope, reader, scan, count)])
            for op, size in [("short", 12), ("prefix", 0), ("scalar", 5), ("unused", 7), (reason, 5),
                             ("borrow" if reader == first else "reject", 12)]:
                events.append((*scope, scan, scan, source, "flat." + op, count, count * size, path))
        corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes path", events)
        fields = "fixture storage phase owner callee calls"
        corpus.save(self.out / "calls.csv", fields, calls)
        self.assertEqual(work.summarize(self.out)["url_scans"], 4)
        corpus.save(self.out / "parser-callers.csv",
                    "record fixture storage phase boundary owner status address samples caller_function caller",
                    [(2, *scope, "snapshot", "path_features", "direct", "12", 2, source, rest)])
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary evidence path owner_pc samples estimated_ns",
                    [(1, *scope, "snapshot", "instruction", f"{first} > {source} > {scan}", "0x11", 3, 12),
                     (2, *scope, "snapshot", "instruction", "path_features", "0x12", 2, 7),
                     (3, *scope, "snapshot", "instruction", f"other > {scan}", "0x13", 5, 23)])
        prepared = {scope[:2]: "other"}
        self.assertEqual(work.url_resolver_costs(self.out, prepared), {"matched": 5})
        rows = {r["reader"]: r for r in corpus.read(self.out / "url-resolver-costs.csv")}
        self.assertEqual([rows[first][k] for k in ("calls", "scans", "query", "borrow", "flat_ns", "records")],
                         ["1", "1", "1", "1", "12.0", "1"])
        self.assertEqual([rows[rest][k] for k in ("calls", "scans", "slash", "reject", "features_ns", "records")],
                         ["3", "3", "3", "3", "7.0", "2"])
        for bad in [calls[1:], calls[:-1], [*calls, calls[1]]]:
            corpus.save(self.out / "calls.csv", fields, bad)
            with self.assertRaises(ValueError):
                work.url_resolver_costs(self.out, prepared)

    def test_token_costs_split_sizing_and_writes_in_the_same_phase(self):
        prefix = ("a", "ordinary")
        token, variable = "hls_packed_token_read", "hls_packed_store_variable"
        probe, store = "hls_packed_observe", "hls_packed_store"
        scope = (*prefix, "seed")
        call_columns = "fixture storage phase function callee id calls path"
        calls = [(*scope, probe, token, 1, 4, f"{probe} > {token}"),
                 (*scope, store, token, 2, 2, f"append > {token}"),
                 (*scope, store, variable, 3, 5, f"append > {variable}"),
                 (*prefix, "read", store, variable, 4, 1, f"append > {variable}")]
        corpus.save(self.out / "calls.csv", call_columns, calls)
        corpus.save(self.out / "hls-url-tokens.csv",
                    "fixture storage phase owner caller alphabet action calls input_bytes accepted rejected stored_bytes",
                    [(*scope, token, probe, "hex", "probe", 3, 48, 3, 0, 0),
                     (*scope, token, probe, "base64url", "probe", 1, 16, 0, 1, 0),
                     (*scope, token, store, "hex", "write", 2, 32, 2, 0, 16),
                     (*scope, variable, store, "base64url", "write", 4, 64, 3, 1, 36)])
        layout = "fixture storage phase owner caller rows invalid_layout invalid_token written copied_bytes packed_bytes"
        data = [(*scope, variable, store, 5, 1, 1, 3, 20, 36), (*prefix, "read", variable, store, 1, 1, 0, 0, 0, 0)]
        corpus.save(self.out / "hls-variable-storage.csv", layout, data)
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary evidence path owner_pc samples estimated_ns",
                    [(1, *scope, "snapshot", "instruction", f"{probe} > {token} > hls_packed_hex_read", "0x11", 2, 18),
                     (2, *scope, "snapshot", "instruction", f"{token} > hls_packed_hex_read", "0x12", 1, 6),
                     (3, *scope, "snapshot", "instruction", f"{variable} > mpd_url_base64url_pack16", "0x13", 3, 21),
                     (4, *scope, "snapshot", "instruction", f"{variable} > mpd_url_base64url_scan", "0x14", 1, 5),
                     (5, *scope, "snapshot", "instruction", token, "0x15", 2, 11),
                     (6, *scope, "snapshot", "instruction", "other > mpd_url_base64url_scan", "0x16", 1, 2),
                     (7, *scope, "snapshot", "transfer_call", variable, "0x17", 4, 9),
                     (8, *prefix, "read", "prepared", "instruction", f"{store} > {variable} > hls_equal_bytes", "0x18", 1, 1),
                     (9, *prefix, "read", "prepared", "instruction", f"{store} > {token}", "0x19", 3, 9)])
        columns = "record fixture storage phase boundary owner status address samples caller_function"
        sites = [(2, *scope, "snapshot", token, "direct", "12", 1, store),
                 (3, *scope, "snapshot", variable, "direct", "13", 3, store),
                 (4, *scope, "snapshot", variable, "direct", "14", 1, store),
                 (5, *scope, "snapshot", token, "no_return", "15", 2, "")]
        corpus.save(self.out / "parser-callers.csv", columns, sites)
        prepared = {prefix: "read"}
        self.assertEqual(work.hls_token_costs(self.out, prepared),
                         dict(matched=8, no_counter=3, no_caller=2, unsampled_groups=1))
        rows = corpus.read(self.out / "hls-token-costs.csv")
        self.assertEqual(len(rows), 7)
        by_id = {r["records"]: r for r in rows}
        self.assertEqual([by_id["1"][k] for k in ("caller", "hex_calls", "base64url_calls", "rejected", "hex_ns")],
                         [probe, "3", "1", "1", "18.0"])
        self.assertEqual((by_id["2"]["caller"], by_id["2"]["stored_bytes"]), (store, "16"))
        self.assertEqual([by_id["3 4"][k] for k in ("call_ids", "calls", "token_calls", "invalid_layout",
                         "copied_bytes", "scan_ns", "pack_ns", "estimated_ns")], ["3", "5", "4", "1", "20", "5.0", "21.0", "26.0"])
        self.assertEqual((by_id["8"]["token_calls"], by_id["8"]["literal_samples"]), ("0", "1"))
        self.assertFalse(by_id[""]["estimated_ns"] or by_id["5"]["calls"] or by_id["9"]["calls"])
        self.assertFalse(any(r["phase"] == "seed" and r["boundary"] == "prepared" for r in rows))
        for bad in ([], [(*data[0][:-1], 48), data[1]], [(*data[0][:6], 0, *data[0][7:]), data[1]]):
            corpus.save(self.out / "hls-variable-storage.csv", layout, bad)
            with self.assertRaises(ValueError):
                work.hls_token_costs(self.out, prepared)
        corpus.save(self.out / "hls-variable-storage.csv", layout, data)
        for bad in ([*sites, sites[0]], [(*sites[0][:7], "99", *sites[0][8:])]):
            corpus.save(self.out / "parser-callers.csv", columns, bad)
            with self.assertRaises(ValueError):
                work.hls_token_costs(self.out, prepared)

    def test_probe_costs_keep_numeric_literals_separate_from_url_prefixes(self):
        prefix = ("a", "packed")
        probe, rule = "hls_packed_observe", "mpd_url_numeric_next"
        reader, match, digits = "measure_row_url", "mpd_matching_prefix", "mpd_url_numeric_read"
        corpus.save(self.out / "calls.csv", "fixture storage phase owner function callee calls",
                    [(*prefix, "size", "events", reader, probe, 20), (*prefix, "size", probe, rule, match, 9),
                     (*prefix, "size", probe, rule, match, 2), (*prefix, "size", probe, probe, match, 18),
                     (*prefix, "size", probe, rule, digits, 12), (*prefix, "read", "events", reader, probe, 1),
                     (*prefix, "read", "other", rule, match, 7)])
        corpus.save(self.out / "numeric-rules.csv", "fixture storage phase caller rows",
                    [(*prefix, "size", probe, 10), (*prefix, "size", "unrelated", 5)])
        fields = "record fixture storage phase boundary evidence path owner_pc samples estimated_ns"
        data = [(1, *prefix, "size", "snapshot", "instruction", f"{probe} > {rule} > {match}", "0x12", 3, 15),
                (2, *prefix, "size", "snapshot", "instruction", f"{probe} > {match}", "0x13", 2, 8),
                (3, *prefix, "size", "snapshot", "instruction", match, "0x14", 1, 5),
                (4, *prefix, "size", "snapshot", "instruction", f"{probe} > {rule} > mpd_url_numeric_at", "0x15", 2, 6),
                (5, *prefix, "size", "snapshot", "driver_call", probe, "0x16", 4, 8),
                (6, *prefix, "size", "snapshot", "instruction", f"{probe} > hls_packed_account_url", "0x17", 4, 9),
                (7, *prefix, "read", "snapshot", "instruction", f"other > {rule} > {match}", "0x18", 1, 2),
                (8, *prefix, "read", "prepared", "instruction", f"events > {reader} > {probe}", "0x19", 1, 1),
                (9, *prefix, "size", "snapshot", "instruction", f"{probe} > mpd_matching_suffix", "0x20", 2, 3),
                (10, *prefix, "size", "snapshot", "instruction", probe, "0x21", 1, 2)]
        corpus.save(self.out / "owners.csv", fields, data)
        sites = "record fixture storage phase boundary owner status address samples caller_function caller"
        direct = [(3, *prefix, "size", "snapshot", match, "direct", "14", 1, rule, probe),
                  (6, *prefix, "size", "snapshot", probe, "direct", "17", 4, reader, "events"),
                  (10, *prefix, "size", "snapshot", probe, "no_return", "21", 1, "", "")]
        corpus.save(self.out / "parser-callers.csv", sites, direct)
        summary = work.hls_probe_costs(self.out, {prefix: "read"})
        self.assertEqual(summary, {"matched": 13, "no_counter": 2, "no_caller": 1, "unsampled_groups": 2})
        rows = corpus.read(self.out / "hls-url-costs.csv")
        self.assertEqual(sum(int(r["samples"]) for r in rows), 16)
        row, = [r for r in rows if r["caller"] == rule and r["function"] == match]
        self.assertEqual([row[k] for k in ("calls", "inline_samples", "return_samples", "estimated_ns", "records")],
                         ["11", "3", "1", "20.0", "1 3"])
        self.assertEqual(sum(int(r["calls"] or 0) for r in rows if r["function"] == match), 29)
        self.assertTrue(all(not r["estimated_ns"] for r in rows if r["status"] == "unsampled"))
        self.assertTrue(all(not r["calls"] for r in rows if r["status"].startswith("no_")))
        for invalid in [[*direct, direct[0]], [(*direct[0][:7], "15", *direct[0][8:])],
                        [*direct, (11, *direct[1][1:])]]:
            corpus.save(self.out / "parser-callers.csv", sites, invalid)
            with self.assertRaises(ValueError):
                work.hls_probe_costs(self.out, {prefix: "read"})

    def test_run_costs_separate_setup_and_measured_calls(self):
        prefix = ("a", "ordinary")
        segment, part = "measure_segment_run", "measure_part_run"
        corpus.save(self.out / "hls-run-sizing.csv", "fixture storage phase function segment part stable",
                    [(*prefix, "size", segment, 3, 0, 2), (*prefix, "size", segment, 2, 0, 1),
                     (*prefix, "size", part, 0, 5, 0), (*prefix, "parse", part, 0, 1, 0)])
        fields = "record fixture storage phase boundary evidence path owner_pc samples estimated_ns"
        data = [(1, *prefix, "size", "snapshot", "instruction", f"events > {segment}", "0x12", 3, 15),
                (2, *prefix, "size", "snapshot", "instruction", "measure_run > extend", "0x13", 2, 12),
                (3, *prefix, "parse", "prepared", "instruction", f"events > {part} > read_fields", "0x14", 1, 5),
                (4, *prefix, "size", "snapshot", "instruction", "measure_run", "0x15", 2, 6),
                (5, *prefix, "size", "snapshot", "driver_call", segment, "0x16", 4, 8),
                (6, *prefix, "size", "snapshot", "instruction", f"{segment} > measure_run", "0x17", 4, 9),
                (7, *prefix, "parse", "snapshot", "instruction", segment, "0x18", 1, 2)]
        corpus.save(self.out / "owners.csv", fields, data)
        sites = "record fixture storage phase boundary owner status address samples caller_function"
        direct = [(2, *prefix, "size", "snapshot", "measure_run", "direct", "13", 2, segment),
                  (4, *prefix, "size", "snapshot", "measure_run", "no_return", "15", 2, "")]
        corpus.save(self.out / "parser-callers.csv", sites, direct)
        summary = work.hls_run_costs(self.out, {prefix: "parse"})
        self.assertEqual(summary, {"matched": 10, "no_caller": 2, "no_counter": 1, "unsampled_groups": 2})
        rows = corpus.read(self.out / "hls-run-costs.csv")
        self.assertEqual(len(rows), 6)
        row, = [r for r in rows if r["function"] == segment and r["phase"] == "size"]
        self.assertEqual([row[k] for k in ("segment", "part", "stable", "setup_samples", "run_samples",
                                           "samples", "setup_ns", "run_ns", "estimated_ns", "records")],
                         ["5", "0", "3", "3", "6", "9", "15.0", "21.0", "36.0", "1 2 6"])
        self.assertEqual(sum(int(r["samples"]) for r in rows), 13)
        self.assertTrue(all(not r["estimated_ns"] for r in rows if r["status"] == "unsampled"))
        self.assertTrue(all(not r["segment"] for r in rows if r["status"].startswith("no_")))
        for invalid in [[*direct, direct[0]], [(*direct[0][:-3], "16", 2, segment)],
                        [*direct, (8, *direct[1][1:])]]:
            corpus.save(self.out / "parser-callers.csv", sites, invalid)
            with self.assertRaises(ValueError):
                work.hls_run_costs(self.out, {prefix: "parse"})

    def test_delimiter_time_joins_inline_and_direct_calls_without_repeating_searches(self):
        prefix = ("a", "ordinary")
        name = "mpd_find_either_byte"
        corpus.save(self.out / "delimiter-blocks.csv",
                    "fixture storage phase owner function caller searches no_vector one two three four longer "
                    "longer_loads vector_loads with_tail",
                    [(*prefix, "read", owner, name, "find", 1, 0, 0, 1, 0, 0, 0, 0, 2, 0)
                     for owner in ("outer", name)] +
                    [(*prefix, "size", "reader", name, "load", 1, 1, 0, 0, 0, 0, 0, 0, 0, 0)])
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary evidence path owner_pc samples estimated_ns",
                    [(1, *prefix, "read", "snapshot", "instruction", f"outer > find > {name}", "0x12", 2, 5),
                     (2, *prefix, "read", "snapshot", "instruction", name, "0x13", 3, 10),
                     (3, *prefix, "read", "prepared", "instruction", name, "0x14", 1, 4),
                     (4, *prefix, "read", "snapshot", "instruction", f"other > {name}", "0x15", 2, 7),
                     (5, *prefix, "read", "snapshot", "driver_call", name, "0x16", 1, 8)])
        fields = "record fixture storage phase boundary owner status address samples caller_function"
        sites = [(2, *prefix, "read", "snapshot", name, "direct", "13", 3, "find"),
                 (3, *prefix, "read", "prepared", name, "no_return", "14", 1, "")]
        corpus.save(self.out / "parser-callers.csv", fields, sites)
        summary = work.delimiter_costs(self.out, {prefix: "read"})
        self.assertEqual(summary, {"matched": 5, "no_caller": 1, "no_counter": 2, "unsampled_groups": 2})
        rows = corpus.read(self.out / "delimiter-costs.csv")
        self.assertEqual(len(rows), 5)
        row, = [r for r in rows if r["status"] == "matched"]
        self.assertEqual([row[k] for k in ("searches", "vector_loads", "inline_samples", "return_samples",
                                           "samples", "estimated_ns", "records")],
                         ["2", "4", "2", "3", "5", "15.0", "1 2"])
        self.assertEqual(sum(int(r["samples"]) for r in rows), 8)
        self.assertEqual(sum(int(r["searches"] or 0) for r in rows), 5)
        self.assertTrue(all(not r["searches"] for r in rows if r["status"].startswith("no_")))
        corpus.save(self.out / "parser-callers.csv", fields, [(*sites[0][:-3], "15", 3, "find")])
        with self.assertRaisesRegex(ValueError, "delimiter caller"):
            work.delimiter_costs(self.out, {prefix: "read"})

    def test_delimiter_depth_matches_loads_hits_and_scalar_tails(self):
        def summarize(depths):
            events = [("search", 8, 400), ("vector", 20, 320), ("ahead", 5, 0), ("scalar", 3, 5),
                      ("first", 6, 257), ("miss", 2, 68), *depths]
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes",
                        [("a", "ordinary", "read", "outer", "inner", "parent", "delimiter." + k, n, b)
                         for k, n, b in events])
            work.summarize(self.out)

        valid = [("depth1", 2, 32), ("depth2", 1, 32), ("depth3", 1, 48),
                 ("depth4", 1, 64), ("longer", 1, 144)]
        summarize(valid)
        row, = corpus.read(self.out / "delimiter-blocks.csv")
        self.assertEqual([int(row[k]) for k in ("searches", "no_vector", "one", "two", "three", "four",
                                                "longer", "longer_loads", "vector_loads", "with_tail")],
                         [8, 2, 2, 1, 1, 1, 1, 9, 20, 1])
        for invalid in (valid[:-1], [*valid[:-1], ("longer", 2, 144)], [("longer", 1, 320)],
                        [("depth1", 20, 320)], [("depth1", 5, 81), ("longer", 1, 239)],
                        [("depth2", 5, 80), ("longer", 1, 240)]):
            with self.subTest(depths=invalid), self.assertRaisesRegex(ValueError, "delimiter blocks"):
                summarize(invalid)

    def test_media_prefix_and_decoder_must_partition_the_same_bytes(self):
        events = [("media.input", 2, 200), ("media.ascii64", 2, 128), ("media.lookahead", 1, 64),
                  ("media.tail", 2, 72), ("utf8.input", 2, 72), ("utf8.tail", 72, 72)]
        def summarize(records):
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes",
                        [("a", "ordinary", "read", "media_utf8_valid", "inner", "parent", *r) for r in records])
            return work.summarize(self.out)
        self.assertEqual(summarize(events)["media_ascii_bytes"], 128)
        with self.assertRaisesRegex(ValueError, "disagree"):
            summarize(events[4:])
        with self.assertRaisesRegex(ValueError, "disagree"):
            summarize([*events[:4], ("utf8.input", 2, 71), ("utf8.tail", 71, 71)])
        with self.assertRaisesRegex(ValueError, "incomplete media"):
            summarize([("media.input", 2, 201), *events[1:]])

    def test_url_marker_loads_account_for_hits_tails_and_bytes_read_ahead(self):
        scope = ("a", "ordinary", "read")
        reader = "mpd_url_first_path_marker_block"
        scan = "mpd_url_flat_relative_tail_scan"
        # Three paths of length 64, 72 and 65. Hits at 5 and 19. A one-byte scalar tail.
        events = [("input", 3, 201), ("block", 7, 112), ("first", 1, 5), ("later", 1, 3),
                  ("query", 1, 59), ("colon", 1, 53), ("tail", 1, 1)]
        flat = [("long", 3, 201), ("prefix", 3, 88), ("scalar", 3, 3), ("unused", 3, 110),
                ("query", 1, 6), ("colon", 1, 20), ("end", 1, 65), ("borrow", 2, 129), ("reject", 1, 72)]

        def summarize(values, paths=flat, parent="9", caller=scan):
            path = f"driver > {caller} > {reader}"
            corpus.save(self.out / "calls.csv", "fixture storage phase owner function callee calls id path",
                        [(*scope, caller, caller, reader, 3, "9", path)])
            rows = [(*scope, reader, reader, caller, parent, path, "marker." + op, n, size)
                    for op, n, size in values]
            rows.extend((*scope, scan, scan, "driver", "8", "driver > " + scan, "flat." + op, n, size)
                        for op, n, size in paths)
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller parent_id path operation "
                        "count bytes", rows)
            return work.summarize(self.out)

        self.assertEqual(summarize(events)["url_marker_reads"], 3)
        row, = corpus.read(self.out / "url-markers.csv")
        self.assertEqual([row[k] for k in ("call_id", "loaded_bytes", "prefix_bytes", "lookahead_bytes",
                                           "remaining_bytes", "tail_bytes")], ["9", "112", "88", "22", "113", "1"])
        for i, (op, n, size) in enumerate(events):
            for wrong in [(op, n + 1, size), (op, n, size + 1)]:
                with self.subTest(wrong=wrong), self.assertRaises(ValueError):
                    summarize(events[:i] + [wrong] + events[i+1:])
        for changes in (dict(parent="7"), dict(paths=[]), dict(caller="other")):
            with self.assertRaises(ValueError):
                summarize(events, **changes)
        # The DASH literal checker also uses the vector reader, independently of flat URL scans.
        self.assertEqual(summarize(events, [], caller="check_literal_path_block")["url_marker_reads"], 3)

    def test_url_scheme_work_tracks_consumed_prefix_and_reason_for_stopping(self):
        scope = ("a", "packed", "read")
        reader = "scheme_length"
        caller = "mpd_url_has_scheme"
        path = f"driver > {caller} > {reader}"
        # x, /path, abc, ab/y, Http://, hTtPs://xy, z:q
        events = [("input", 7, 33), ("short", 1, 1), ("initial", 1, 5), ("end", 1, 3), ("stop", 1, 2),
                  ("http", 1, 4), ("https", 1, 5), ("other", 1, 1), ("remaining", 5, 12)]
        call = (*scope, caller, caller, reader, 7, "9", path)

        def summarize(values, calls=(call,), parent="9", owner=reader):
            corpus.save(self.out / "calls.csv", "fixture storage phase owner function callee calls id path", calls)
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller parent_id path operation "
                        "count bytes", [(*scope, owner, reader, caller, parent, path, "scheme." + op, n, size)
                                        for op, n, size in values])
            return work.summarize(self.out)

        self.assertEqual(summarize(events)["url_scheme_reads"], 7)
        row, = corpus.read(self.out / "url-schemes.csv")
        self.assertEqual([row[k] for k in ("caller", "name_bytes", "examined_bytes", "unexamined_bytes", "path")],
                         [caller, "15", "20", "13", path])
        for i, (op, n, size) in enumerate(events):
            for wrong in [(op, n + 1, size), (op, n, size + 1)]:
                with self.subTest(wrong=wrong), self.assertRaises(ValueError):
                    summarize(events[:i] + [wrong] + events[i+1:])
        for changes in (dict(calls=[]), dict(calls=[call, call]), dict(parent="8"), dict(owner="other")):
            with self.assertRaises(ValueError):
                summarize(events, **changes)
        with self.assertRaises(ValueError):
            summarize([*events, ("unknown", 1, 0)])

    def test_url_reader_costs_separate_inline_callers_and_direct_calls(self):
        key = ("a", "packed", "read")
        marker = "mpd_url_first_path_marker_block"
        scan = "mpd_url_flat_relative_tail_scan"
        for name, caller, fields in [("marker", scan, work.URL_MARKER_FIELDS),
                                     ("scheme", "mpd_url_has_scheme", work.URL_SCHEME_FIELDS)]:
            corpus.save(self.out / f"url-{name}s.csv", "fixture storage phase caller " + " ".join(fields),
                        [(*key, caller, 2, *([0] * (len(fields) - 1)))])
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary evidence path samples estimated_ns "
                    "owner_pc", [(1, *key, "snapshot", "instruction", "mpd_url_has_scheme > scheme_length > ascii_alpha",
                                  4, 12, "0x11"), (2, *key, "snapshot", "instruction", marker, 1, 2, "0x22"),
                                 (3, *key, "prepared", "instruction", "resolve > scheme_length", 2, 7, "0x33"),
                                 (4, *key, "prepared", "instruction", marker, 8, 24, "0x44"),
                                 (5, *key, "prepared", "instruction", "resolve", 5, 32, "0x55")])
        corpus.save(self.out / "parser-callers.csv", "record fixture storage phase boundary owner status address "
                    "samples caller_function caller",
                    [(2, *key, "snapshot", marker, "direct", "22", 1, scan, "resolve_packed_row")])
        prepared = {key[:2]: "read"}
        self.assertEqual(work.url_scheme_costs(self.out, prepared),
                         dict(matched=4, no_counter=2, unsampled_groups=1))
        self.assertEqual(work.url_marker_costs(self.out, prepared),
                         dict(matched=1, no_caller=8, unsampled_groups=1))
        for name, record in [("scheme", "1"), ("marker", "2")]:
            rows = corpus.read(self.out / f"url-{name}-costs.csv")
            matched, = (r for r in rows if r["status"] == "matched")
            self.assertEqual((matched["boundary"], matched["records"], matched["calls"]), ("snapshot", record, "2"))
            self.assertEqual(sum(r["boundary"] == "prepared" for r in rows), 2)

    def test_url_scan_counts_reconcile_lengths_and_markers(self):
        events = [("short", 1, 5), ("medium", 1, 16), ("long", 1, 64), ("prefix", 3, 32),
                  ("scalar", 3, 14), ("unused", 3, 39), ("end", 1, 5), ("query", 1, 8),
                  ("colon", 1, 33), ("borrow", 2, 21), ("reject", 1, 64)]
        def summarize(data):
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes",
                        [("a", "ordinary", "read", "outer", "inner", "parent", "flat." + op, n, b)
                         for op, n, b in data])
            return work.summarize(self.out)
        result = summarize(events)
        self.assertEqual((result["url_scans"], result["url_scalar_bytes"]), (3, 14))
        row, = corpus.read(self.out / "url-paths.csv")
        self.assertEqual((row["input_bytes"], row["consumed_bytes"], row["reject"]), ("85", "46", "1"))
        for i, (op, n, b) in enumerate(events):
            for wrong in [(op, n + 1, b), (op, n, b + 1)]:
                with self.subTest(wrong=wrong), self.assertRaisesRegex(ValueError, "incomplete URL"):
                    summarize(events[:i] + [wrong] + events[i+1:])

    def test_hls_tag_counts_and_bytes_must_match_each_caller(self):
        events = [("input", 6, 90), ("extinf", 3, 32), ("byterange", 1, 21),
                  ("named", 1, 30), ("other", 1, 7)]

        def summarize(data, split=False):
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes",
                        [("a", "ordinary", "read", "outer", "inner", "other" if split and i == 1 else "parent",
                          "tag." + op, n, b) for i, (op, n, b) in enumerate(data)])
            return work.summarize(self.out)

        result = summarize(events)
        self.assertEqual((result["hls_tags"], result["hls_extinf"]), (6, 3))
        row, = corpus.read(self.out / "hls-tags.csv")
        self.assertEqual((row["input_bytes"], row["extinf_bytes"], row["other"]), ("90", "32", "1"))
        with self.assertRaisesRegex(ValueError, "incomplete HLS"):
            summarize(events, split=True)
        for i, (op, n, b) in enumerate(events):
            for wrong in [(op, n + 1, b), (op, n, b + 1)]:
                with self.subTest(wrong=wrong), self.assertRaisesRegex(ValueError, "incomplete HLS"):
                    summarize(events[:i] + [wrong] + events[i+1:])
        with self.assertRaisesRegex(ValueError, "incomplete HLS"):
            summarize([("input", 1, 7), ("extinf", 1, 7)])

    def test_xml_reference_scans_need_type_length_and_result(self):
        events = [("text", 2, 65), ("attribute", 1, 16), ("short", 1, 1),
                  ("medium", 1, 16), ("long", 1, 64), ("hit", 2, 80), ("miss", 1, 1), ("checked", 2, 80)]

        def summarize(data):
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes",
                        [("a", "ordinary", "read", "outer", "inner", "parent", "reference." + op, n, b)
                         for op, n, b in data])
            return work.summarize(self.out)

        result = summarize(events)
        self.assertEqual((result["xml_references"], result["xml_reference_hits"]), (3, 2))
        row, = corpus.read(self.out / "xml-references.csv")
        self.assertEqual((row["input_bytes"], row["medium_bytes"], row["miss"]), ("81", "16", "1"))
        for i, (op, n, b) in enumerate(events):
            for wrong in [(op, n + 1, b), (op, n, b + 1)]:
                with self.subTest(wrong=wrong), self.assertRaisesRegex(ValueError, "XML reference"):
                    summarize(events[:i] + [wrong] + events[i+1:])
        with self.assertRaisesRegex(ValueError, "XML reference"):
            summarize([("text", 1, 16), ("short", 1, 16), ("miss", 1, 16)])
        self.assertEqual(summarize(events[:-1]+[("checked", 2, 50)])["xml_reference_bytes"], 50)

    def test_xml_value_scalars_and_vector_tails_are_disjoint(self):
        def summarize(events, kind="value"):
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes",
                        [("a", "ordinary", "read", "outer", "inner", "parent", kind + "." + op, n, b)
                         for op, n, b in events])
            return work.summarize(self.out)

        data = [("input", 2, 43), ("vector", 2, 32), ("ascii", 1, 16), ("prefix", 1, 5),
                ("plain", 11, 11), ("entity", 1, 5), ("other", 1, 4), ("invalid", 1, 2), ("done", 1, 37),
                ("before", 1, 28), ("amp", 1, 5), ("after", 1, 8), ("literal", 1, 0)]
        result = summarize(data)
        self.assertEqual((result["xml_value_calls"], result["xml_value_scalars"], result["xml_value_plain"]),
                         (2, 13, 11))
        for i in range(len(data)):
            with self.subTest(missing=data[i]), self.assertRaises(ValueError):
                summarize(data[:i] + data[i+1:])
        full = [("input", 1, 7), ("entity", 1, 5), ("full", 1, 2), ("amp", 1, 5),
                ("before", 1, 0), ("after", 1, 0)]
        with self.assertRaises(ValueError):
            summarize(full)
        self.assertEqual(summarize(full, "decode")["xml_value_scalars"], 1)
        for broken in [[("input", 1, 3), ("entity", 1, 3), ("done", 1, 1)],
                       [("input", 1, 3), ("other", 1, 3), ("done", 1, 4)],
                       [("input", 1, 4), ("plain", 3, 4), ("done", 1, 4)]]:
            with self.assertRaises(ValueError):
                summarize(broken)

    def test_xml_entity_spans_account_for_literal_and_encoded_bytes(self):
        def summarize(events, kind="value"):
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes",
                        [("a", "ordinary", "read", "outer", "inner", "parent", kind + "." + op, n, b)
                         for op, n, b in events])
            return work.summarize(self.out)

        # x&lt;&gt;&apos;&quot;123&#65;&#x41;y followed by a separate literal value "zz".
        events = [("input", 2, 38), ("plain", 7, 7), ("entity", 6, 31), ("done", 2, 13),
                  ("before", 1, 1), ("between", 5, 3), ("after", 1, 1), ("literal", 1, 2),
                  ("angle", 2, 8), ("quote", 2, 12), ("decimal", 1, 5), ("hex", 1, 6)]
        for kind in ("value", "decode"):
            result = summarize(events, kind)
            self.assertEqual((result["xml_entity_values"], result["xml_before_entity_bytes"]), (1, 1))
            row, = corpus.read(self.out / "xml-entity-spans.csv")
            self.assertEqual((row["kind"], row["entities"], row["between_bytes"]), (kind, "6", "3"))
            self.assertEqual((row["decimal"], row["hex_bytes"], row["literal_bytes"]), ("1", "6", "2"))
        for i in range(4, len(events)):
            op, n, size = events[i]
            for changed in ([], [(op, n + 1, size)], [(op, n, size + 1)]):
                with self.subTest(op=op, changed=changed), self.assertRaises(ValueError):
                    summarize(events[:i] + changed + events[i+1:])
        for new in ([("angle", 2, 7), ("quote", 2, 13)], [("decimal", 1, 3), ("hex", 1, 8)],
                    [("decimal", 1, 7), ("hex", 1, 4)]):
            i = 8 if new[0][0] == "angle" else 10
            with self.assertRaises(ValueError):
                summarize(events[:i] + new + events[i+2:])
        empty = [("input", 1, 0), ("done", 1, 0), ("literal", 1, 0)]
        self.assertEqual(summarize(empty)["xml_entity_values"], 0)
        with self.assertRaises(ValueError):
            summarize(empty[:2] + [("between", 1, 0), ("amp", 1, 5)])

    def test_xml_text_distinguishes_terminators_and_vector_lookahead(self):
        def summarize(kind, events):
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes",
                        [("a", "ordinary", "read", "outer", "inner", "parent", kind + "." + op, n, b)
                         for op, n, b in events])
            return work.summarize(self.out)

        # One CDATA terminator at offset 13, one unterminated body with
        # three scalar probes and two bytes left and one extra vector pair.
        events = [("input", 2, 23), ("vector", 1, 16), ("extra", 1, 32), ("ahead", 1, 2),
                  ("close", 1, 5), ("scalar", 3, 3), ("end", 1, 2)]
        result = summarize("cdata", events)
        self.assertEqual((result["text_scans"], result["text_body_bytes"], result["text_scalar_probes"]), (2, 16, 3))
        self.assertEqual(summarize("xmltext", [("input", 1, 9), ("open", 1, 3), ("scalar", 7, 7)])["text_body_bytes"], 6)
        for i in range(len(events)):
            name, n, size = events[i]
            with self.subTest(field=name), self.assertRaises(ValueError):
                summarize("cdata", events[:i] + [(name, n, size + 1)] + events[i+1:])
        with self.assertRaises(ValueError):
            summarize("xmltext", events)
        with self.assertRaises(ValueError):
            summarize("cdata", [("input", 1, 9), ("open", 1, 3), ("scalar", 7, 7)])

    def test_xml_attribute_lengths_reconcile_skipped_bytes_and_search_terminators(self):
        scans = [("double", 6, 95), ("single", 3, 9), ("empty", 1, 7), ("invalid", 1, 2),
                 ("truncated", 1, 0), ("quote", 4, 85), ("less", 1, 3), ("end", 1, 2),
                 ("one", 1, 1), ("tiny", 2, 6), ("block", 1, 16), ("long", 1, 64), ("tiny", 1, 3)]
        searches = [("search", 6, 89), ("scalar", 6, 89), ("first", 4, 85), ("second", 1, 3), ("miss", 1, 1)]

        def summarize(events, delimiters, phase="read"):
            prefixes = [("a", "ordinary", "read", "lexer", "open", "document", "assignment." + field, n, size * n)
                        for quote, n, _ in events if quote in ("single", "double")
                        for field, size in (("input", 1), ("before", 0), ("after", 0), ("one_" + quote, 3))]
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes",
                        prefixes + [("a", "ordinary", "read", "lexer", "scan_attribute_value", "open", "attribute." + op, n, b)
                         for op, n, b in events] +
                        [("a", "ordinary", phase, "lexer", "find", "scan_attribute_value", "delimiter." + op, n, b)
                         for op, n, b in delimiters])
            return work.summarize(self.out)

        result = summarize(scans, searches)
        self.assertEqual((result["attribute_scans"], result["attribute_searches"], result["attribute_body_bytes"]),
                         (9, 6, 90))
        row, = corpus.read(self.out / "xml-attributes.csv")
        self.assertEqual((row["tiny"], row["tiny_bytes"], row["end"]), ("3", "9", "1"))
        for i in range(len(scans)):
            with self.subTest(missing=scans[i]), self.assertRaises(ValueError):
                summarize(scans[:i] + scans[i+1:], searches)
        for changed in ([], [("search", 6, 90), *searches[1:]], [*searches[:2], ("first", 5, 88), searches[-1]]):
            with self.assertRaises(ValueError):
                summarize(scans, changed)
        for changed in ([], [*scans[:-1], ("short", 1, 3)], [*scans[:-1], ("unknown", 1, 3)]):
            with self.assertRaises(ValueError):
                summarize(changed, searches)
        with self.assertRaises(ValueError):
            summarize(scans, searches, "resize")
        self.assertEqual(summarize(scans[1:5], [])["attribute_searches"], 0)

    def test_xml_assignments_cover_names_spacing_and_rejected_syntax(self):
        events = [("input", 9, 18), ("before", 8, 3), ("after", 7, 2),
                  ("invalid", 1, 0), ("no_equal", 1, 3), ("no_quote", 1, 4),
                  ("one_single", 1, 3), ("one_double", 1, 3), ("long_single", 1, 5),
                  ("long_double", 1, 6), ("spaced_double", 1, 6), ("spaced_single", 1, 6)]
        scans = [("single", 3, 10), ("double", 3, 11), ("empty", 6, 21)]

        def summarize(assignments, values=scans, owner="lexer"):
            data = [("a", "ordinary", "read", "lexer", "open", "xml", "assignment." + op, n, size)
                    for op, n, size in assignments]
            data += [("a", "ordinary", "read", owner, "scan_attribute_value", "open", "attribute." + op, n, size)
                     for op, n, size in values]
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes", data)
            return work.summarize(self.out)

        result = summarize(events)
        self.assertEqual((result["assignment_attempts"], result["assignment_prefix_bytes"]), (9, 29))
        record, = corpus.read(self.out / "xml-assignments.csv")
        self.assertEqual((record["name_bytes"], record["before_bytes"], record["after_bytes"]), ("18", "3", "2"))
        for i, (op, n, size) in enumerate(events):
            with self.subTest(missing=op), self.assertRaises(ValueError):
                summarize(events[:i] + events[i+1:])
            with self.subTest(bytes=op), self.assertRaises(ValueError):
                summarize(events[:i] + [(op, n, size + 1)] + events[i+1:])
        for altered in ([("double", 6, 21), scans[2]], [], [("single", 6, 21), scans[2]]):
            with self.assertRaises(ValueError):
                summarize(events, altered)
        for assignments in ([], [*events, ("unknown", 1, 0)]):
            with self.assertRaises(ValueError):
                summarize(assignments)
        with self.assertRaises(ValueError):
            summarize(events, owner="wrong")
        self.assertEqual(summarize([("input", 1, 0), ("invalid", 1, 0)], [])["assignment_prefix_bytes"], 0)

    def test_hls_decimal_edges_account_for_the_trimmed_input_and_each_fallback_digit(self):
        reader = "read_decimal_with_fields"
        scope = ("a", "ordinary", "read")
        path = "driver > read_extinf_fraction > " + reader
        # Empty, padded 1.5, 0.10000000000000001, 1x, a bare point, overflow and a 16-digit integer.
        events = [("empty", 1, 0), ("fields", 1, 5), ("number", 5, 347), ("trim", 6, 2), ("exact", 1, 3),
                  ("wide", 2, 328), ("retry", 3, 19), ("whole", 327, 327), ("fraction", 17, 17), ("point", 2, 2),
                  ("accepted", 2, 0), ("missing", 1, 0), ("invalid", 1, 1), ("overflow", 1, 0)]
        call = (*scope, "read_extinf_fraction", "read_extinf_fraction", reader, 7, "9", path)

        def summarize(values, calls=(call,), parent="9", owner=reader):
            corpus.save(self.out / "calls.csv", "fixture storage phase owner function callee calls id path", calls)
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller parent_id path operation "
                        "count bytes", [(*scope, owner, reader, "read_extinf_fraction", parent, path,
                                         "decimal." + op, n, size) for op, n, size in values])
            return work.summarize(self.out)

        summary = summarize(events)
        self.assertEqual((summary["hls_decimal_reads"], summary["hls_decimal_fallbacks"]), (7, 5))
        row, = corpus.read(self.out / "hls-decimals.csv")
        self.assertEqual([row[k] for k in ("call_id", "input_bytes", "trim_bytes", "wide", "wide_bytes",
                                           "fraction", "rejected", "path")], ["9", "352", "2", "2", "328", "17", "4", path])
        for i, (op, n, size) in enumerate(events):
            with self.subTest(missing=op), self.assertRaises(ValueError):
                summarize(events[:i] + events[i+1:])
            with self.subTest(bytes=op), self.assertRaises(ValueError):
                summarize(events[:i] + [(op, n, size + 1)] + events[i+1:])
        for changes in (dict(calls=[]), dict(calls=[call, call]), dict(parent="8"), dict(owner="other")):
            with self.assertRaises(ValueError):
                summarize(events, **changes)
        with self.assertRaises(ValueError):
            summarize([*events, ("other", 1, 0)])

    def test_hls_decimal_costs_keep_the_trim_caller_and_prepared_boundary(self):
        key = ("a", "packed", "read")
        reader = "read_decimal_with_fields"
        fields = work.HLS_DECIMAL_FIELDS
        values = dict(calls=2, input_bytes=21, exact=1, wide=1, fraction=17, accepted=1)
        corpus.save(self.out / "hls-decimals.csv", "fixture storage phase " + " ".join(fields),
                    [(*key, *(values.get(k, 0) for k in fields))])
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary evidence path samples estimated_ns "
                    "owner_pc", [(1, *key, "snapshot", "instruction", reader, 4, 12, "0x11"),
                                 (2, *key, "snapshot", "instruction", "mpd_trim_utf8", 1, 2, "0x22"),
                                 (3, *key, "prepared", "instruction", reader + " > hls_read_decimal_fields", 2, 7, "0x33"),
                                 (4, *key, "snapshot", "instruction", "mpd_trim_utf8", 8, 24, "0x44")])
        corpus.save(self.out / "parser-callers.csv", "record fixture storage phase boundary owner status address "
                    "samples caller_function caller",
                    [(2, *key, "snapshot", "mpd_trim_utf8", "direct", "22", 1, reader, reader)])
        self.assertEqual(work.hls_decimal_costs(self.out, {key[:2]: "read"}), {"matched": 7})
        prepared, snapshot = corpus.read(self.out / "hls-decimal-costs.csv")
        self.assertEqual((prepared["fields_ns"], prepared["records"]), ("7.0", "3"))
        self.assertEqual((snapshot["fraction"], snapshot["trim_ns"], snapshot["records"]), ("17", "2.0", "1 2"))

    def test_hls_range_work_counts_fast_and_checked_paths_per_call_site(self):
        reader = "mpd_parse_hls_byte_range_utf8"
        scope = ("a", "ordinary", "read")
        path = f"driver > read_events > {reader}"
        # Empty, 15, 47@88888888, 1@3, 1@+2, 3x, @, and a 19-byte explicit range.
        events = [("empty", 1, 0), ("short", 6, 23), ("long", 1, 19), ("prefix", 7, 7),
                  ("whole", 1, 2), ("at", 4, 11), ("size", 2, 3), ("narrow", 1, 1),
                  ("wide", 1, 8), ("retry", 1, 2), ("search", 2, 20), ("bare", 1, 2),
                  ("split", 1, 19), ("implicit", 1, 2), ("explicit", 2, 23), ("invalid", 2, 3)]

        def run(items=events, calls=8, parent="4"):
            corpus.save(self.out / "calls.csv", "fixture storage phase owner function callee calls id path",
                        [(*scope, "read_events", "read_range", reader, calls, "4", path)])
            data = [(*scope, reader, reader, "read_range", "range." + op, n, size, parent, path)
                    for op, n, size in items]
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes "
                        "parent_id path", data)
            return work.summarize(self.out)

        summary = run()
        self.assertEqual((summary["hls_range_reads"], summary["hls_fast_ranges"]), (8, 2))
        row, = corpus.read(self.out / "hls-ranges.csv")
        self.assertEqual([row[k] for k in ("input_bytes", "owner", "caller", "invalid", "wide", "offset_digits",
                                           "prefix_bytes", "search_bytes")],
                         ["42", "read_events", "read_range", "3", "1", "9", "7", "20"])
        corpus.save(self.out / "parser-callers.csv", "record", [])
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary evidence path samples estimated_ns",
                    [(1, *scope, "snapshot", "instruction", reader + " > mpd_read_short_decimal_prefix", 2, 20),
                     (2, *scope, "prepared", "instruction", reader, 3, 7)])
        self.assertEqual(work.hls_range_costs(self.out, {scope[:2]: "read"}), {"matched": 5})
        rows = corpus.read(self.out / "hls-range-costs.csv")
        self.assertEqual([(r["calls"], r["fast"], r["digits_samples"], r["records"]) for r in rows],
                         [("8", "2", "0", "2"), ("8", "2", "2", "1")])
        for bad in (dict(parent="5"), dict(calls=7), dict(items=events + [("other", 1, 0)])):
            with self.assertRaises(ValueError):
                run(**bad)
        for i in range(len(events)):
            with self.subTest(missing=events[i][0]), self.assertRaises(ValueError):
                run(events[:i] + events[i+1:])
        for i, size in ((0, 1), (2, 18), (3, 6), (7, 8), (8, 7), (10, 19), (14, 42)):
            with self.subTest(bad_bytes=events[i][0]), self.assertRaises(ValueError):
                run(events[:i] + [(*events[i][:2], size)] + events[i+1:])

    def test_hls_source_costs_link_dispatch_history_and_unsampled_seeks(self):
        api = "mpd_hls_prepare_packed_media_source_utf8"
        marker, history, seek = "hls-variable-scan", "hls-history-read", "hls-history-seek-read"
        prefix = ("a", "ordinary")
        columns = "record fixture storage boundary phase evidence owner operation samples estimated_ns"
        owners = [(1, *prefix, "snapshot", marker, "instruction", "uses_hls_variables", "", 4, 10),
                  (2, *prefix, "snapshot", history, "driver_call", "sample_history_at", "fread", 3, 5),
                  (3, *prefix, "snapshot", history, "instruction", "sample_history_at", "", 1, 1.5)]
        corpus.save(self.out / "owners.csv", columns, owners)
        corpus.save(self.out / "hls-variable-scans.csv",
                    "fixture storage searches consumed_bytes loaded_bytes samples estimated_ns",
                    [(*prefix, 8, 21, 33, 4, 10)])
        corpus.save(self.out / "history-callbacks.csv", "fixture storage api phase requests read_bytes samples estimated_ns",
                    [(*prefix, api, history, 3, 101, 4, 6.5), (*prefix, api, seek, 1, 7, 0, 0)])
        fields = "record fixture storage api phase sample_owner operation samples estimated_ns"
        sites = [(2, *prefix, api, history, "sample_history_at", "fread", 3, 5),
                 (3, *prefix, api, history, "sample_history_at", "", 1, 1.5)]
        corpus.save(self.out / "history-sites.csv", fields, sites)
        self.assertEqual(work.hls_source_costs(self.out), {"matched": 8, "unsampled_groups": 1})
        rows = {r["phase"]: r for r in corpus.read(self.out / "hls-source-costs.csv")}
        self.assertEqual([rows[marker][k] for k in ("requests", "source_bytes", "loaded_bytes", "records")],
                         ["8", "21", "33", "1"])
        self.assertEqual([rows[history][k] for k in ("source", "requests", "source_bytes", "file_samples", "records")],
                         [api, "3", "101", "3", "2 3"])
        self.assertEqual((rows[seek]["status"], rows[seek]["estimated_ns"]), ("unsampled", ""))
        for bad in [sites[:1], sites + sites[:1], [(*sites[0][:-1], 6), sites[1]], [(1, *sites[0][1:]), sites[1]]]:
            corpus.save(self.out / "history-sites.csv", fields, bad)
            with self.assertRaises(ValueError):
                work.hls_source_costs(self.out)

    def test_expansion_costs_keep_token_work_with_the_callee_and_match_each_copy_to_a_call(self):
        scope = ("a", "ordinary", "apply")
        line, token, apply = "read_expansion_line", "expand_source_token", "apply_variable_token"
        path = "source > " + token
        fields = "fixture storage phase owner callee calls id parent_id path"
        edges = [(*scope, "source", line, 5, 1, 0, "source > " + line),
                 (*scope, line, work.HLS_VARIABLE_READER, 4, 2, 1, "source > " + line + " > " + work.HLS_VARIABLE_READER),
                 (*scope, line, "mpd_hls_next_variable_line_utf8", 4, 3, 1,
                  "source > " + line + " > mpd_hls_next_variable_line_utf8"),
                 (*scope, "source", token, 3, 4, 0, path),
                 (*scope, token, apply, 3, 5, 4, path + " > " + apply),
                 (*scope, apply, "read_definition", 1, 6, 5, path + " > " + apply + " > read_definition")]
        corpus.save(self.out / "calls.csv", fields, edges)
        corpus.save(self.out / "delimiter-search.csv", "fixture storage phase owner searches consumed_bytes",
                    [(*scope, line, 2, 42)])
        copies = "fixture storage phase owner function operation calls bytes parent_id path"
        move = (*scope, token, "append_replay", "memcpy", 4, 35, 4, path)
        keep = (*scope, token, "own_source_definition", "memcpy", 2, 7, 4, path)
        corpus.save(self.out / "transfers.csv", copies, [move, keep])
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary evidence path owner_pc samples estimated_ns",
                    [(1, *scope, "snapshot", "instruction", apply + " > find_variable", "0x31", 2, 55),
                     (2, *scope, "prepared", "instruction", token + " > append_replay", "0x42", 1, 21),
                     (3, *scope, "snapshot", "instruction", "mpd_hls_next_variable_line_utf8", "0x51", 4, 66)])
        sites = "record fixture storage phase boundary owner status address caller caller_function samples"
        callers = [(1, *scope, "snapshot", apply, "direct", "31", token, token, 2),
                   (3, *scope, "snapshot", "mpd_hls_next_variable_line_utf8", "direct", "51", line, line, 4)]
        corpus.save(self.out / "parser-callers.csv", sites, callers)
        prepared = {scope[:2]: "apply"}
        self.assertEqual(work.hls_expansion_costs(self.out, prepared), {"matched": 7, "unsampled_groups": 3})
        rows = {(r["reader"], r["boundary"]): r for r in corpus.read(self.out / "hls-expansion-costs.csv")}
        self.assertEqual(len(rows), 6)
        row = rows[line, "snapshot"]
        self.assertEqual([row[k] for k in ("calls", "visits", "slices", "searches", "searched_bytes", "slice_samples")],
                         ["5", "4", "4", "2", "42", "4"])
        row = rows[token, "prepared"]
        self.assertEqual([row[k] for k in ("applications", "copies", "copied_bytes", "retained_bytes", "copy_samples")],
                         ["3", "4", "35", "7", "1"])
        row = rows[apply, "snapshot"]
        self.assertEqual([row[k] for k in ("definitions", "lookup_samples", "call_ids", "records")],
                         ["1", "2", "5", "1"])
        self.assertEqual(rows[token, "snapshot"]["status"], "unsampled")
        for bad in [edges[1:], edges + edges[:1], edges[:-2], [*edges[:4], (*edges[4][:-2], 1, edges[4][-1])],
                    [*edges[:2], (*edges[2][:-4], 5, *edges[2][-3:]), *edges[3:]]]:
            corpus.save(self.out / "calls.csv", fields, bad)
            with self.assertRaises(ValueError):
                work.hls_expansion_costs(self.out, prepared)
        corpus.save(self.out / "calls.csv", fields, edges)
        for bad in [(*move[:-2], 1, path), (*move[:-1], "other > " + token), (*move[:-4], 7, 35, 4, path)]:
            corpus.save(self.out / "transfers.csv", copies, [bad])
            with self.assertRaises(ValueError):
                work.hls_expansion_costs(self.out, prepared)
        corpus.save(self.out / "transfers.csv", copies, [move])
        corpus.save(self.out / "parser-callers.csv", sites, [(*callers[0][:-4], "30", token, token, 2)])
        with self.assertRaises(ValueError):
            work.hls_expansion_costs(self.out, prepared)

    def test_variable_visits_link_uri_tokens_and_colon_checks_to_their_own_callback(self):
        reader = work.HLS_VARIABLE_READER
        key = ("media", "ordinary", "apply", "7", "apply > " + reader)
        events = Counter(input=4, input_bytes=64, uri=1, uri_bytes=12, definition=1, definition_bytes=20,
                         attributes=1, attributes_bytes=22, ignored=1, ignored_bytes=8, bare=1, bare_bytes=8,
                         colon=1, colon_bytes=11, hint=1, hint_bytes=3, brace=4, brace_bytes=7, literal=1,
                         context=2, context_bytes=5, excluded=1, reference=2, reference_bytes=8,
                         stopped=1, absent=1, absent_bytes=2, caller="apply")
        scan = Counter(search=9, first=7, first_bytes=22, miss=2, miss_bytes=10)
        child = Counter(replay_token=3)

        def run(c, search=scan, sinks=child):
            return work.hls_variable_lines(self.out, {key: c}, {key: ("apply", "apply", 4)},
                                           {key: sinks}, {key: search})

        self.assertEqual(run(events.copy()), {"hls_variable_visits": 4, "hls_variable_references": 2})
        row, = corpus.read(self.out / "hls-variable-lines.csv")
        self.assertEqual([row[k] for k in ("call_id", "sink", "callbacks", "trimmed_bytes", "searches",
                                           "searched_bytes", "path")], ["7", "replay_token", "3", "62", "9", "32", key[-1]])
        for update in (dict(input=5), dict(input_bytes=61), dict(definition_bytes=13), dict(hint_bytes=0),
                       dict(context=0), dict(excluded=0), dict(incomplete=1), dict(brace=8), dict(caller="other"),
                       dict(colon=0), dict(stopped=3), dict(reference_bytes=5)):
            with self.assertRaises(ValueError):
                run(Counter({**events, **update}))
        for field in ("search", "first", "miss", "first_bytes", "miss_bytes"):
            with self.assertRaises(ValueError):
                run(events.copy(), scan + Counter({field: 1}))
        for sinks in (Counter(), Counter(replay_token=2), Counter(replay_token=2, expand_source_token=1)):
            with self.assertRaises(ValueError):
                run(events.copy(), sinks=sinks)

    def test_variable_visits_count_early_errors_and_zero_length_searches(self):
        key = ("x", "ordinary", "read", "9", "read > " + work.HLS_VARIABLE_READER)
        events = Counter(input=3, input_bytes=15, empty=1, incomplete=1, incomplete_bytes=13,
                         uri=1, uri_bytes=2, brace=1, brace_bytes=1, unterminated=1, caller="read")
        scan = Counter(search=2, first=1, first_bytes=1, miss=1)
        args = {key: ("read", "read", 3)}, {key: Counter(write_variable_token=2)}, {key: scan}
        work.hls_variable_lines(self.out, {key: events.copy()}, *args)
        row, = corpus.read(self.out / "hls-variable-lines.csv")
        self.assertEqual([row[k] for k in ("reference", "unterminated", "incomplete", "searches", "searched_bytes")],
                         ["0", "1", "1", "2", "1"])
        for update in (dict(incomplete_bytes=12), dict(empty_bytes=1), dict(unterminated_bytes=1), dict(stopped=1)):
            with self.assertRaises(ValueError):
                work.hls_variable_lines(self.out, {key: Counter({**events, **update})}, *args)
        with self.assertRaises(ValueError):
            work.hls_variable_lines(self.out, {}, *args)

    def test_xml_control_search_counts_group_lookahead_and_unread_bytes_separately(self):
        reader, cleanup = work.XML_CONTROL_READERS
        key = ("x", "ordinary", "clean", "3", "driver > " + reader)
        events = Counter(input=2, input_bytes=110, group=1, group_bytes=64, low=1, low_bytes=64, mask=3,
                         mask_bytes=48, block=1, block_bytes=16, found=1, found_bytes=35, tail=1,
                         tail_bytes=14, miss=1, miss_bytes=30, caller="driver")

        def run(c, n=2):
            entries = {reader: {key: ("driver", "driver", n)}, cleanup: {}}
            return work.xml_control_scans(self.out, {key: c}, {}, entries)

        self.assertEqual(run(events.copy()), {"xml_control_searches": 2, "xml_cleanup_checks": 0})
        r, = corpus.read(self.out / "xml-controls.csv")
        self.assertEqual([r[k] for k in ("vector_bytes", "known_bytes", "consumed_bytes", "ahead_bytes",
                                         "unused_bytes", "call_id", "path")], ["80", "35", "65", "29", "16", "3", key[-1]])
        for update in (dict(block=2), dict(group=0), dict(mask=1), dict(mask=5, mask_bytes=80),
                       dict(found=0), dict(miss_bytes=81), dict(tail=0), dict(low=0, low_bytes=0), dict(caller="other")):
            with self.assertRaises(ValueError):
                run(Counter({**events, **update}))
        run(Counter(empty=1, invalid=2, caller="driver"), 3)
        run(Counter(input=1, input_bytes=36, miss=1, miss_bytes=36, tail=1, tail_bytes=36, caller="driver"), 1)
        with self.assertRaises(ValueError):
            run(events.copy(), 1)

    def test_xml_control_cleanup_accounts_for_the_utf8_suffix_after_a_second_control(self):
        search, reader = work.XML_CONTROL_READERS
        key = ("x", "ordinary", "read", "6", "read_document > " + reader)
        events = Counter(input=2, input_bytes=91, known=2, known_bytes=36, block=7, block_bytes=112,
                         clean=4, clean_bytes=64, prefix=3, prefix_bytes=5, ascii=3, ascii_bytes=3,
                         valid=1, valid_bytes=67, multiple=1, multiple_bytes=19, caller="read_document")

        def run(c, n=2):
            entries = {reader: {key: ("read_document", "read_document", n)}, search: {}}
            return work.xml_control_scans(self.out, {}, {key: c}, entries)

        self.assertEqual(run(events.copy()), {"xml_control_searches": 0, "xml_cleanup_checks": 2})
        r, = corpus.read(self.out / "xml-controls.csv")
        self.assertEqual([r[k] for k in ("vector_bytes", "consumed_bytes", "suffix_bytes", "valid", "multiple")],
                         ["112", "72", "19", "1", "1"])
        for update in (dict(input=1), dict(input_bytes=90), dict(known_bytes=0), dict(prefix=2), dict(clean=3),
                       dict(prefix_bytes=46), dict(ascii_bytes=4), dict(valid=2), dict(valid_bytes=71),
                       dict(multiple_bytes=18), dict(invalid=1), dict(caller="other")):
            with self.assertRaises(ValueError):
                run(Counter({**events, **update}))
        run(Counter(input=1, input_bytes=4, known=1, known_bytes=1, ascii=1, ascii_bytes=1,
                    scalar=1, scalar_bytes=3, single=1, single_bytes=4, caller="read_document"), 1)
        run(Counter(input=1, input_bytes=4, known=1, known_bytes=3, invalid=1, invalid_bytes=4,
                    caller="read_document"), 1)
        run(Counter(input=1, input_bytes=3, known=1, known_bytes=1, ascii=2, ascii_bytes=2,
                    bad_tail=1, bad_tail_bytes=1, caller="read_document"), 1)

    def test_transfer_sources_verify_unit_and_inline_callee_across_owner_changes(self):
        scope = ("a", "ordinary", "read")
        fields = "fixture storage phase module pc owner function site caller call_site operation calls bytes"
        counters = [(*scope, "lib", "10", "size", "copy", "x:1", "size", "x:7", "memcpy", 2, 16),
                    (*scope, "lib", "14", "size", "copy", "x:1", "size", "x:8", "memcpy", 1, 80),
                    (*scope, "lib", "20", "size", "copy", "x:1", "size", "x:7", "memcpy", 2, 20),
                    (*scope, "lib", "18", "resolve", "write", "", "resolve", "x:2", "memcpy", 3, 480),
                    (*scope, "lib", "1a", "resolve", "resolve", "", "resolve", "x:2", "memcpy", 9, 900),
                    (*scope, "driver", "10", "size", "copy", "x:1", "size", "x:7", "memcpy", 4, 8)]
        corpus.save(self.out / "transfers.csv", fields, counters)
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary evidence owner path context_function "
                    "context_site operation samples estimated_ns",
                    [(1, *scope, "snapshot", "transfer_call", "copy", "copy", "copy", "x:1", "memcpy", 3, 5),
                     (2, *scope, "prepared", "transfer_call", "resolve", "resolve > write", "resolve", "x:2",
                      "memcpy", 2, 7),
                     (3, *scope, "prepared", "transfer_call", "resolve", "resolve > other", "resolve", "x:2",
                      "memcpy", 1, 3)])
        paths = "fixture storage phase records owner object"
        corpus.save(self.out / "owner-paths.csv", paths, [(*scope, "1", "copy", "a.o")])
        corpus.save(self.out / "prepared-owner-paths.csv", paths, [(*scope, "2 3", "resolve", "a.o")])
        inventory = {("a.o", "size"): (16, bytes(8)), ("a.o", "resolve"): (24, bytes(8)),
                     ("b.o", "size"): (32, bytes(8))}

        def run():
            return work.transfer_source_costs(self.out, {scope[:2]: "read"}, "lib", inventory)

        self.assertEqual(run(), dict(matched=5, no_counter=1, unsampled_groups=4))
        rows = {r["records"]: r for r in corpus.read(self.out / "transfer-source-costs.csv") if r["records"]}
        self.assertEqual([rows["1"][k] for k in ("object", "calls", "bytes", "counter_owners", "sample_owners",
                                                "counter_pcs")], ["a.o", "3", "96", "size", "copy", "10 14"])
        self.assertEqual([rows["2"][k] for k in ("inline_callee", "bytes", "status")], ["write", "480", "matched"])
        self.assertEqual((rows["3"]["status"], rows["3"]["calls"]), ("no_counter", ""))
        corpus.save(self.out / "transfers.csv", fields, [(*counters[0][:4], "18", *counters[0][5:])])
        with self.assertRaises(ValueError):
            run()

    def test_transfer_source_evidence_checks_the_exact_frame(self):
        r = dict(evidence="transfer_call", owner="resolve", path="resolve > write", context_function="resolve",
                 context_site="x:2", operation="memcpy")
        row = dict(function="resolve", site="x:2", inline_callee="write", operation="memcpy",
                   sample_owners="resolve", object="a.o")
        self.assertTrue(work.cost_evidence("transfer-source", row, r))
        for key in ("function", "site", "inline_callee", "operation", "sample_owners"):
            self.assertFalse(work.cost_evidence("transfer-source", {**row, key: "other"}, r))
        for path in ("resolve", "resolve > middle > write", "other > write", "resolve > resolve > write"):
            self.assertFalse(work.cost_evidence("transfer-source", row, {**r, "path": path}))
        self.assertFalse(work.cost_evidence("transfer-source", row, {**r, "evidence": "instruction"}))

    def test_transfer_source_coverage_rejects_another_object_with_the_same_owner(self):
        scope = ("a", "ordinary", "read")
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary evidence owner path context_function "
                    "context_site operation samples estimated_ns owner_module",
                    [(1, *scope, "snapshot", "transfer_call", "copy", "copy", "copy", "x:1", "memcpy", 3, 5, "lib")])
        paths = "fixture storage phase records owner object"
        corpus.save(self.out / "owner-paths.csv", paths, [(*scope, "1", "copy", "a.o")])
        corpus.save(self.out / "prepared-owner-paths.csv", paths, [])
        fields = "fixture storage phase boundary status samples estimated_ns records"
        for name in work.COST_VIEWS:
            corpus.save(self.out / (name + "-costs.csv"), fields, [])
        columns = fields + " function site inline_callee operation sample_owners object"
        row = (*scope, "snapshot", "matched", 3, 5, "1", "copy", "x:1", "", "memcpy", "copy")
        report = self.out / "transfer-source-costs.csv"
        corpus.save(report, columns, [(*row, "a.o")])
        self.assertEqual(work.cost_coverage(self.out), {"single": 3})
        corpus.save(report, columns, [(*row, "b.o")])
        with self.assertRaises(ValueError):
            work.cost_coverage(self.out)

    def test_transfer_costs_keep_distinct_source_sites_and_prepared_work(self):
        key = ("a", "ordinary", "read")
        fields = "fixture storage phase owner function site operation calls bytes empty small medium large bulk"
        rows = [(*key, "read_events", "copy", "c:34", "memcpy", 2, 8, 0, 2, 0, 0, 0),
                (*key, "read_events", "copy", "c:34", "memcpy", 1, 80, 0, 0, 0, 1, 0)]
        corpus.save(self.out / "transfers.csv", fields, rows)
        corpus.save(self.out / "owners.csv", "record fixture storage phase boundary evidence owner context_function "
                    "context_site operation samples estimated_ns",
                    [(1, *key, "snapshot", "transfer_call", "read_events", "copy", "c:34", "memcpy", 3, 5),
                     (2, *key, "prepared", "transfer_call", "read_events", "copy", "c:35", "memcpy", 2, 7),
                     (3, *key, "prepared", "instruction", "read_events", "copy", "c:34", "", 8, 30)])
        self.assertEqual(work.transfer_costs(self.out, {key[:2]: "read"}),
                         {"matched": 3, "no_counter": 2, "unsampled_groups": 1})
        rows = {r["status"]: r for r in corpus.read(self.out / "transfer-costs.csv")}
        self.assertEqual([rows["matched"][k] for k in ("calls", "bytes", "small", "large", "records")],
                         ["3", "88", "2", "1", "1"])
        self.assertEqual((rows["no_counter"]["calls"], rows["no_counter"]["records"]), ("", "2"))

    def test_long_comparison_units_keep_unverified_jumps_separate_from_direct_calls(self):
        scope = ("a", "ordinary", "read")
        reader = "mpd_bytes_equal_long"
        names = "fixture storage phase owner caller path calls input_bytes loaded_bytes equal different first middle last"
        corpus.save(self.out / "byte-equality.csv", names, [
            (*scope, "same", "run", "run > same", 3, 96, 80, 2, 1, 1, 0, 0),
            (*scope, "other", "run", "run > other", 5, 120, 80, 0, 5, 5, 0, 0)])

        def hit(unit, parent, n, i):
            edge = dict(zip(("fixture", "storage", "phase"), scope), owner=parent, callee=reader, id=str(i),
                        calls=str(n), path=f"run > {parent} > {reader}")
            return (("run", ((unit, parent), (unit, reader))), edge)

        paths = {(*scope, "a.o", reader): [hit("a.o", "same", 3, 1)], (*scope, "b.o", reader): [hit("b.o", "other", 5, 2)]}
        columns = "record fixture storage phase boundary evidence owner path samples estimated_ns owner_pc"
        corpus.save(self.out / "owners.csv", columns, [
            (1, *scope, "snapshot", "instruction", reader, reader, 2, 4, "0xa1"),
            (2, *scope, "snapshot", "instruction", reader, reader + " > mpd_bytes_equal_short", 3, 9, "0xb2"),
            (3, *scope, "prepared", "instruction", reader, reader, 1, 6, "0xb3")])
        columns = "fixture storage phase records owner object"
        corpus.save(self.out / "owner-paths.csv", columns, [(*scope, "1", reader, "a.o"), (*scope, "2", reader, "b.o")])
        corpus.save(self.out / "prepared-owner-paths.csv", columns, [(*scope, "3", reader, "b.o")])
        corpus.save(self.out / "parser-callers.csv", "record fixture storage phase boundary owner address samples "
                    "status caller", [(1, *scope, "snapshot", reader, "a1", 2, "direct", "same"),
                                       (2, *scope, "snapshot", reader, "b2", 3, "unverified", "")])
        jumps = "record sampled sampled_object status matching_paths stack_matches samples evidence_ids"
        corpus.save(self.out / "parser-jumps.csv", jumps, [(2, reader, "b.o", "single", 1, "b0", 3, "2")])
        prepared = {scope[:2]: "read"}
        self.assertEqual(work.equality_unit_costs(self.out, prepared, paths), dict(matched=6, unsampled_groups=1))
        rows = {r["records"]: r for r in corpus.read(self.out / "equality-unit-costs.csv")}
        self.assertEqual([rows["1"][k] for k in ("object", "calls", "input_bytes", "direct_samples", "call_ids")],
                         ["a.o", "3", "96", "2", "1"])
        self.assertEqual([rows["2"][k] for k in ("object", "calls", "jump_samples", "direct_samples", "call_ids")],
                         ["b.o", "5", "3", "0", "2"])
        self.assertEqual((rows["3"]["unverified_samples"], rows["3"]["boundary"]), ("1", "prepared"))
        self.assertEqual((rows[""]["status"], rows[""]["object"]), ("unsampled", "a.o"))
        # A caller path with identical names in two units has no byte split.
        paths[*scope, "a.o", reader] = [hit("a.o", "same", 2, 1)]
        paths[*scope, "b.o", reader].append(hit("b.o", "same", 1, 3))
        work.equality_unit_costs(self.out, prepared, paths)
        rows = {r["records"]: r for r in corpus.read(self.out / "equality-unit-costs.csv")}
        self.assertEqual([rows["1"][k] for k in ("calls", "shared_path_calls", "input_bytes")], ["2", "2", "0"])
        self.assertEqual([rows["2"][k] for k in ("calls", "shared_path_calls", "input_bytes")], ["6", "1", "120"])
        with self.assertRaises(ValueError):
            work.equality_unit_costs(self.out, prepared, {})
        corpus.save(self.out / "parser-jumps.csv", jumps, [(2, reader, "b.o", "single", 1, "b0", 3, "1")])
        with self.assertRaises(ValueError):
            work.equality_unit_costs(self.out, prepared, paths)
        corpus.save(self.out / "parser-jumps.csv", jumps, [(2, reader, "a.o", "single", 1, "a0", 3, "1")])
        with self.assertRaises(ValueError):
            work.equality_unit_costs(self.out, prepared, paths)

    def test_byte_equality_costs_require_direct_or_inline_evidence(self):
        key = ("a", "packed", "read")
        reader = "mpd_bytes_equal_long"
        corpus.save(self.out / "byte-equality.csv", "fixture storage phase owner calls input_bytes loaded_bytes "
                    "overlap_bytes unused_bytes equal different common_prefix_bytes",
                    [(*key, "owner", 2, 80, 64, 0, 16, 1, 1, 6)])
        corpus.save(self.out / "parser-callers.csv", "record fixture storage phase boundary owner status address "
                    "samples caller_function caller",
                    [(1, *key, "snapshot", reader, "direct", "11", 4, "mpd_bytes_equal", "owner"),
                     (2, *key, "snapshot", reader, "unverified", "22", 2, "", "")])
        corpus.save(self.out / "owners.csv",
                    "record fixture storage phase boundary evidence owner path samples estimated_ns owner_pc",
                    [(1, *key, "snapshot", "instruction", reader, reader + " > mpd_bytes_equal_short", 4, 10, "0x11"),
                     (2, *key, "snapshot", "instruction", reader, reader, 2, 3, "0x22"),
                     (3, *key, "snapshot", "instruction", "owner", "owner > " + reader, 3, 8, "0x33")])
        self.assertEqual(work.equality_costs(self.out, {key[:2]: "size"}), {"matched": 7, "no_caller": 2})
        loose, known = corpus.read(self.out / "equality-costs.csv")
        self.assertEqual([known[k] for k in ("owner", "calls", "input_bytes", "tail_samples", "records")],
                         ["owner", "2", "80", "4", "1 3"])
        self.assertEqual((loose["status"], loose["owner"], loose["calls"]), ("no_caller", "", ""))

    def test_scoped_cost_views_reject_swapped_sites_and_boundaries(self):
        owner_fields = "record fixture storage boundary phase evidence owner_module owner operation context_function " \
            "context_site samples estimated_ns"
        prefix = ("a", "ordinary", "snapshot")
        history = (*prefix, "hls-history-read")
        read = (*prefix, "read")
        owners = [(1, *history, "driver_call", "driver", "sample_history_at", "fread", "read_at", "f:1", 1, 4),
                  (2, *read, "transfer_call", "library", "resolve", "memcpy", "write_span", "url:2", 3, 5),
                  (3, *read, "driver_call", "driver", "read_at", "fread", "read_at", "f:1", 1, 4)]
        corpus.save(self.out / "owners.csv", owner_fields, owners)
        fields = "fixture storage boundary phase status samples estimated_ns records"
        for name in work.COST_VIEWS:
            corpus.save(self.out / (name + "-costs.csv"), fields, [])
        source = self.out / "hls-source-costs.csv"
        transfer = self.out / "transfer-costs.csv"
        columns = fields + " owner function site operation"
        row = (*read, "matched", 3, 5, "2", "resolve", "write_span", "url:2", "memcpy")
        corpus.save(source, fields, [(*history, "matched", 1, 4, "1")])
        corpus.save(transfer, columns, [row])
        self.assertEqual(work.cost_coverage(self.out), {"single": 4, "outside": 1})
        for i in range(-4, 0):
            changed = list(row)
            changed[i] = "other"
            corpus.save(transfer, columns, [changed])
            with self.assertRaises(ValueError):
                work.cost_coverage(self.out)
        corpus.save(transfer, columns, [row])
        corpus.save(source, fields, [(*read, "matched", 1, 4, "3")])
        with self.assertRaises(ValueError):
            work.cost_coverage(self.out)

    def test_line_loads_follow_each_batch_reader_even_when_the_line_helper_is_shared(self):
        media, master = "mpd_hls_read_media_event_batch", "mpd_hls_read_master_event_batch"
        line = "mpd_hls_next_line_utf8"
        rows = []
        for reader, n, depth in ((media, 16, "depth1"), (master, 80, "longer")):
            path = f"driver > {reader} > {line}"
            for op, count, size in (("search", 1, n), ("vector", n // 16, n), ("ahead", 1, 0),
                                    ("first", 1, n), (depth, 1, n)):
                rows.append(("a", "ordinary", "read", line, "find", line, "delimiter." + op, count, size, path))
            for op in ("input", "plain", "kept"):
                rows.append(("a", "ordinary", "read", line, "trim", line, "line." + op, 1, n - 1, path))
        header = "fixture storage phase owner function caller operation count bytes path"
        corpus.save(self.out / "work.csv", header, rows)
        work.summarize(self.out)
        details = {r["owner"]: r for r in corpus.read(self.out / "hls-lines.csv")}
        self.assertEqual((details[media]["lf_one"], details[media]["lf_loaded_bytes"]), ("1", "16"))
        self.assertEqual((details[master]["lf_longer"], details[master]["lf_longer_loads"]), ("1", "5"))
        combined, = corpus.read(self.out / "delimiter-blocks.csv")
        self.assertEqual(combined["vector_loads"], "6")

        # Switching the two paths preserves all totals for the physical helper.
        for markers in (("delimiter.depth1", "delimiter.longer"), ("delimiter.vector",)):
            wrong = [(*r[:-1], rows[8 if i < 8 else 0][-1])
                     if r[6] in markers
                     else r for i, r in enumerate(rows)]
            corpus.save(self.out / "work.csv", header, wrong)
            with self.assertRaises(ValueError):
                work.summarize(self.out)

    def test_hls_line_framing_matches_delimiter_reads_and_actual_trims(self):
        events = [("input", 6, 12), ("empty", 1, 0), ("cr", 2, 2), ("trim", 3, 6), ("blank", 1, 1),
                  ("left", 2, 1), ("right", 2, 1), ("plain", 1, 2), ("stripped", 1, 2), ("kept", 4, 7)]
        delimiters = [("search", 6, 65), ("scalar", 6, 17), ("first", 5, 15), ("miss", 1, 2)]
        media = "mpd_hls_read_media_event_batch"
        line = "mpd_hls_next_line_utf8"
        trim = "mpd_hls_trim_line_utf8"
        direct = "mpd_hls_read_media_event_line"

        def summarize(operations, searches=delimiters, caller=media, source=media):
            data = [("a", "ordinary", "read", trim, trim, line, "line." + op, n, size,
                     f"driver > {caller} > {line} > {trim}") for op, n, size in operations]
            data += [("a", "ordinary", "read", line, "find", line, "delimiter." + op, n, size,
                      f"driver > {source} > {line}") for op, n, size in searches]
            data += [("a", "ordinary", "read", direct, trim, direct, "line." + op, 1, 3,
                      f"driver > {direct}") for op in ("input", "plain", "kept")]
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes path", data)
            return work.summarize(self.out)

        entry = ("a", "ordinary", "read", direct, 1, f"driver > {direct}")
        helper = ("a", "ordinary", "read", trim, 6, f"driver > {media} > {line} > {trim}")
        corpus.save(self.out / "calls.csv", "fixture storage phase callee calls path", [entry, helper])
        result = summarize(events)
        self.assertEqual((result["hls_lines"], result["hls_trim_calls"], result["hls_kept_bytes"]), (7, 3, 10))
        rows = {r["owner"]: r for r in corpus.read(self.out / "hls-lines.csv")}
        self.assertEqual((rows[media]["lf"], rows[media]["final"], rows[media]["dropped"]), ("5", "1", "2"))
        self.assertEqual((rows[direct]["lf"], rows[direct]["final"]), ("", ""))
        self.assertEqual((rows[media]["helper_calls"], rows[direct]["helper_calls"]), ("6", "0"))
        for i, (op, n, size) in enumerate(events):
            with self.subTest(missing=op), self.assertRaises(ValueError):
                summarize(events[:i] + events[i+1:])
            with self.subTest(changed=op), self.assertRaises(ValueError):
                summarize(events[:i] + [(op, n, size + 1)] + events[i+1:])
        for bad in ([], [*events, ("unknown", 1, 0)]):
            with self.assertRaises(ValueError):
                summarize(bad)
        with self.assertRaises(ValueError):
            summarize(events, [])
        with self.assertRaises(ValueError):
            summarize(events, source="mpd_hls_read_master_event_batch")
        with self.assertRaises(ValueError):
            summarize(events, [("search", 6, 65), ("scalar", 6, 18), ("first", 5, 16), ("miss", 1, 2)])
        for calls in ([entry], [entry, helper, helper], [entry, (*helper[:-1], f"driver > {direct} > {trim}")]):
            corpus.save(self.out / "calls.csv", "fixture storage phase callee calls path", calls)
            with self.assertRaisesRegex(ValueError, "HLS trim helper"):
                summarize(events)
        for caller, n in (("elsewhere", 1), ("driver", 2)):
            corpus.save(self.out / "calls.csv", "fixture storage phase callee calls path",
                        [("a", "ordinary", "read", direct, n, f"{caller} > {direct}"), helper])
            with self.assertRaises(ValueError):
                summarize(events)
        (self.out / "calls.csv").unlink()
        with self.assertRaises(ValueError):
            summarize(events)

    def test_streamed_work_rows_are_lazy_and_preserve_csv_fields(self):
        table = self.out / "work.csv"
        table.write_text('fixture,caller\r\n"test,one","line\nbreak"\r\ntwo,\r\n', encoding="utf-8-sig")
        rows = corpus.iter_rows(table)
        first = next(rows)
        self.assertEqual(first, {"fixture": "test,one", "caller": "line\nbreak"})
        self.assertEqual([first, *rows], corpus.read(table))
        with patch.object(corpus.csv, "DictReader", side_effect=ValueError("deferred")):
            rows = corpus.iter_rows(table)
            with self.assertRaisesRegex(ValueError, "deferred"):
                next(rows)

    def test_segment_and_part_storage_reconcile_each_call_path(self):
        prefix = ("a", "packed", "read")
        base = "driver > read_events"
        branch = base + " > append_compact_row"
        compact = "hls_compact_append"
        events = [
            ("segment", [("uri", 4, 53), ("affix", 2, 20), ("recipe", 1, 21), ("visit", 1, 12),
                         ("literal", 1, 0), ("computed", 3, 0), ("duration", 1, 0), ("range", 1, 0),
                         ("inline", 1, 0), ("callback", 1, 0), ("valid", 3, 0), ("invalid", 1, 0),
                         ("present", 3, 0), ("gap", 1, 0), ("whole", 2, 0), ("explicit", 1, 0),
                         ("inferred", 1, 0), ("pending", 1, 3), ("direct", 3, 0),
                         ("commit", 3, 0), ("accepted", 4, 0)]),
            ("part", [("uri", 3, 36), ("ordinary", 2, 22), ("numeric_url", 1, 14), ("computed", 3, 0),
                      ("inline", 3, 0), ("valid", 3, 0), ("present", 3, 0), ("whole", 2, 0), ("bad_range", 1, 0),
                      ("commit", 2, 0), ("accepted", 2, 0), ("failed", 1, 0)])]

        def summarize(data=events, calls=5, path=branch):
            corpus.save(self.out / "calls.csv", "fixture storage phase callee calls path",
                        [(*prefix, compact, calls, path + " > " + compact)])
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes path",
                        [(*prefix, "read_events", "append_segment", "read_events", kind + "." + op, n, size,
                          branch if op == "commit" else base + " > profile_live_row")
                         for kind, entries in data for op, n, size in entries] +
                        [(*prefix, compact, compact, "append_compact_row", "compact." + op, calls, 0,
                          path + " > " + compact) for op in ("append", "first")])
            return work.summarize(self.out)

        summary = summarize()
        self.assertEqual((summary["hls_segment_rows"], summary["hls_part_rows"], summary["hls_pending_parts"]),
                         (4, 3, 3))
        rows = {r["kind"]: r for r in corpus.read(self.out / "hls-live-rows.csv")}
        self.assertEqual(set(rows), {"segment", "part"})
        self.assertEqual((rows["segment"]["pending_parts"], rows["segment"]["path"]), ("3", base))
        self.assertEqual((rows["part"]["failed"], rows["part"]["uri_bytes"]), ("1", "36"))
        self.assertEqual((rows["part"]["numeric_url"], rows["part"]["numeric_url_bytes"]), ("1", "14"))
        self.assertEqual((rows["segment"]["recipe"], rows["segment"]["recipe_bytes"]), ("1", "21"))
        for kind, values in events:
            for i, (op, count, size) in enumerate(values):
                other = [r for r in events if r[0] != kind]
                with self.subTest(missing=(kind, op)), self.assertRaises(ValueError):
                    summarize(other + [(kind, values[:i] + values[i+1:])])
                with self.subTest(size=(kind, op)), self.assertRaises(ValueError):
                    changed = values[:i] + [(op, count, 0 if op == "pending" else size + 1)] + values[i+1:]
                    summarize(other + [(kind, changed)])
        for options in (dict(calls=4), dict(path="other > read_events"), dict(data=[]),
                        dict(data=events + [("part", [("pending", 1, 2)])]),
                        dict(data=events + [("segment", [("other", 1, 0)])])):
            with self.assertRaises(ValueError):
                summarize(**options)
        with self.assertRaises(ValueError):
            summarize([events[0], ("part", [(("explicit" if op == "bad_range" else op), n, size)
                                            for op, n, size in events[1][1]])])

    def test_long_comparisons_reconcile_position_overlap_and_actual_calls(self):
        helper = "mpd_bytes_equal_long"
        path = f"driver > reader > {helper}"
        prefix = ("a", "ordinary", "read")
        # Lengths 16, 40 and 69 differ at 0, 23 and 68. Length 35 matches.
        values = [("small", 1, 16), ("medium", 2, 75), ("large", 1, 69), ("block", 9, 144),
                  ("tail", 2, 8), ("read", 2, 11), ("overlap", 2, 3), ("equal", 1, 35),
                  ("block_diff", 2, 23), ("tail_diff", 1, 68), ("first", 1, 16),
                  ("middle", 1, 40), ("last", 1, 69), ("ahead", 3, 23), ("unused", 3, 8)]

        def summarize(events, calls=4, stack=path):
            corpus.save(self.out / "calls.csv", "fixture storage phase callee calls path",
                        [(*prefix, helper, calls, stack)])
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes path",
                        [(*prefix, helper, helper, "reader", "equality." + op, n, size, path)
                         for op, n, size in events])
            return work.summarize(self.out)

        summary = summarize(values)
        self.assertEqual((summary["long_comparisons"], summary["long_comparison_bytes"]), (4, 160))
        r, = corpus.read(self.out / "byte-equality.csv")
        self.assertEqual((r["owner"], r["caller"], r["path"]), ("reader", "driver", "driver > reader"))
        self.assertEqual((r["common_prefix_bytes"], r["loaded_bytes"], r["overlap_bytes"]), ("91", "155", "3"))
        for i, (op, n, size) in enumerate(values):
            with self.subTest(missing=op), self.assertRaises(ValueError):
                summarize(values[:i] + values[i+1:])
            with self.subTest(bytes=op), self.assertRaises(ValueError):
                summarize(values[:i] + [(op, n, size + 1)] + values[i+1:])
        for extra in (dict(calls=5), dict(stack=f"other > reader > {helper}")):
            with self.assertRaises(ValueError):
                summarize(values, **extra)
        with self.assertRaises(ValueError):
            summarize([*values, ("bad", 1, 0)])

    def test_hls_duration_keeps_distinct_sizing_paths_with_the_same_parent(self):
        prefix = ("a", "packed", "measure")
        paths = [f"probe > {mode} > measure_media_storage > measure_media_events"
                 for mode in ("measure_packed_parts", "measure_ordinary_storage")]
        helper = "read_extinf_fraction"
        corpus.save(self.out / "calls.csv", "fixture storage phase callee calls path",
                    [(*prefix, helper, 1, f"{p} > {helper}") for p in paths])
        events = [("number", 6), ("framed", 5), ("title", 0), ("width3", 3)]
        work_rows = [(*prefix, "measure_media_events", "read_extinf", "measure_media_events",
                      "duration." + op, 1, size, p if op == "number" else f"{p} > {helper}")
                     for p in paths for op, size in events]
        corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes path",
                    work_rows)
        work.summarize(self.out)
        rows = corpus.read(self.out / "hls-durations.csv")
        self.assertEqual(len(rows), 2)
        self.assertCountEqual([(r["path"], r["calls"]) for r in rows], [(p, "1") for p in paths])
        corpus.save(self.out / "calls.csv", "fixture storage phase callee calls path",
                    [(*prefix, helper, 2, f"{paths[0]} > {helper}")])
        with self.assertRaises(ValueError):
            work.summarize(self.out)

    def test_hls_duration_paths_match_searches_widths_and_original_calls(self):
        # Six raw values: 6 / 1,a / 1.23, / 2.345,title / 10, / x
        prefix = ("a", "ordinary", "read")
        outer, inner = "measure_media_events", "read_extinf_fraction"
        path = f"driver > {outer} > {inner}"
        values = [("number", 3, 9), ("fields", 3, 15), ("digit", 2, 2), ("framed", 1, 4),
                  ("fraction", 1, 5), ("general", 1, 2), ("invalid", 1, 1), ("title", 4, 6),
                  ("width2", 1, 2), ("width3", 1, 3)]
        delimiters = [("search", 3, 15), ("first", 2, 9), ("miss", 1, 1), ("scalar", 3, 10)]

        def summarize(events, scans=delimiters, caller="driver", calls=4):
            corpus.save(self.out / "calls.csv", "fixture storage phase callee calls path",
                        [(*prefix, inner, calls, f"{caller} > {outer} > {inner}")])
            data = [(*prefix, outer, outer, outer, "duration." + op, n, size,
                     f"driver > {outer}" if op in ("number", "fields", "digit") else path)
                    for op, n, size in events]
            data += [(*prefix, inner, "search", inner, "delimiter." + op, n, size, path) for op, n, size in scans]
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes path", data)
            return work.summarize(self.out)

        with patch.object(work, "iter_rows", wraps=work.iter_rows) as reader:
            info = summarize(values)
        self.assertCountEqual([call.args[0].name for call in reader.call_args_list], ["calls.csv", "work.csv"])
        self.assertEqual((info["hls_durations"], info["hls_fraction_reads"]), (6, 4))
        row, = corpus.read(self.out / "hls-durations.csv")
        self.assertEqual((row["owner"], row["caller"], row["number_bytes"], row["title_bytes"]),
                         (outer, "driver", "14", "6"))
        self.assertEqual((row["fields"], row["digit"], row["width2"], row["width3"]), ("3", "2", "1", "1"))
        for i, (op, n, size) in enumerate(values):
            with self.subTest(missing=op), self.assertRaises(ValueError):
                summarize(values[:i] + values[i+1:])
            with self.subTest(size=op), self.assertRaises(ValueError):
                summarize(values[:i] + [(op, n, size + 1)] + values[i+1:])
        for extra in (dict(scans=[]), dict(calls=5), dict(caller="other"),
                      dict(scans=[("search", 3, 15), ("first", 2, 10), ("miss", 1, 1), ("scalar", 3, 11)])):
            with self.assertRaises(ValueError):
                summarize(values, **extra)
        with self.assertRaises(ValueError):
            summarize([*values, ("width8", 1, 8)])

    def test_xml_names_reconcile_first_character_and_terminators(self):
        def summarize(events):
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes",
                        [("a", "ordinary", "read", "outer", "inner", "parent", "name." + op, n, b)
                         for op, n, b in events])
            return work.summarize(self.out)

        data = [("input", 4, 0), ("rejected", 1, 0), ("empty", 1, 0), ("end", 1, 5), ("stop", 1, 2),
                ("ascii", 4, 4), ("unicode", 1, 3), ("range", 7, 7)]
        result = summarize(data)
        self.assertEqual((result["xml_name_reads"], result["xml_name_ranges"]), (4, 7))
        for i in range(len(data)):
            with self.subTest(missing=data[i]), self.assertRaises(ValueError):
                summarize(data[:i] + data[i+1:])
        for n in (2, 8):
            with self.assertRaises(ValueError):
                summarize(data[:-1] + [("range", n, n)])
        self.assertEqual(summarize(data[:-1] + [("range", 3, 3)])["xml_name_ranges"], 3)

    def test_joined_url_reasons_require_exact_paired_transfers(self):
        labels = "fixture storage phase owner function caller operation count bytes module pc site call_site parent_id path"
        input_key = ("a", "packed", "read", "measure_row_url", "measure_row_url", "measure_media_events")
        copy_key = ("a", "packed", "read", "resolve_row_full", "resolve_row_full", "measure_row_url")
        site = ("lib", "7", "a.c:1", "b.c:2", "1", "entry")
        events = [(*input_key, "joined." + k, n, b, *site) for k, n, b in
                  [("directory", 2, 20), ("tail", 2, 14), ("initial", 1, 16), ("short_head", 1, 18),
                   ("variable", 1, 18), ("plain", 1, 16)]]
        events.extend([(*copy_key, "transfer.memcpy", 4, 34, *site), (*copy_key, "size.small", 4, 34, *site)])

        def summarize(records):
            corpus.save(self.out / "work.csv", labels, records)
            return work.summarize(self.out)

        result = summarize(events)
        row, = corpus.read(self.out / "hls-url-sizing.csv")
        self.assertEqual((result["joined_urls"], result["joined_url_bytes"]), (2, 34))
        self.assertEqual((row["short_head"], row["variable_bytes"], row["directory_bytes"]), ("1", "18", "20"))
        for i in range(len(events)):
            with self.subTest(missing=i), self.assertRaises(ValueError):
                summarize(events[:i] + events[i+1:])
        shifted = [(*e[:2], "other", *e[3:]) for e in events[-2:]]
        with self.assertRaisesRegex(ValueError, "copies differ"):
            summarize([*events[:-2], *shifted])
        with self.assertRaisesRegex(ValueError, "copies differ"):
            summarize(events[-2:])

    def test_utf8_run_transitions_and_disjoint_groups(self):
        events = [("input", 1, 61), ("scalar", 20, 54), ("first", 1, 3),
                  ("two", 10, 20), ("three", 6, 18), ("four", 4, 16), ("same", 15, 0),
                  ("single", 1, 1), ("change", 2, 0), ("gap", 1, 3), ("tail", 7, 7),
                  ("group2", 1, 16), ("group3", 1, 15), ("group4", 1, 16)]

        def summarize(records):
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes",
                        [("a", "ordinary", "read", "outer", "inner", "parent", "utf8." + k, n, b)
                         for k, n, b in records])
            return work.summarize(self.out)

        result = summarize(events)
        row, = corpus.read(self.out / "utf8-runs.csv")
        self.assertEqual((row["runs"], row["preceding_ascii_bytes"], row["grouped_bytes"]), ("5", "7", "47"))
        self.assertEqual((result["utf8_runs"], result["utf8_grouped_scalars"], result["utf8_grouped_bytes"]),
                         (5, 17, 47))
        for event in [("same", 1, 0), ("two", 1, 2), ("group3", 1, 15), ("group2", 1, 15)]:
            with self.subTest(event=event), self.assertRaises(ValueError):
                summarize([*events, event])
        pure = [("input", 1, 16), ("scalar", 8, 16), ("two", 8, 16), ("first", 1, 0), ("same", 7, 0)]
        with self.assertRaisesRegex(ValueError, "transitions"):
            summarize(pure)
        self.assertEqual(summarize([*pure, ("group2", 1, 16)])["utf8_grouped_scalars"], 8)
        final = [("input", 1, 15), ("scalar", 5, 15), ("three", 5, 15), ("first", 1, 0), ("same", 4, 0)]
        self.assertEqual(summarize(final)["utf8_grouped_scalars"], 0)

    def test_qname_prefixes_and_rejected_local_parts_account_for_all_input(self):
        def summarize(events):
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes",
                        [("a", "ordinary", "read", "outer", "inner", "parent", "qname." + op, n, b)
                         for op, n, b in events])
            return work.summarize(self.out)

        # S, MPD, xml:id, xml:9
        data = [("input", 4, 15), ("one", 1, 1), ("plain", 1, 3), ("colon", 2, 8),
                ("local", 1, 2), ("reject", 1, 1)]
        result = summarize(data)
        self.assertEqual((result["xml_qnames"], result["xml_qname_single"], result["xml_qname_probes"]),
                         (4, 1, 12))
        for i in range(len(data)):
            with self.subTest(missing=data[i]), self.assertRaises(ValueError):
                summarize(data[:i] + data[i+1:])
        for width, op in ((0, "one"), (2, "one"), (1, "plain")):
            with self.assertRaises(ValueError):
                summarize([("input", 1, width), (op, 1, width)])
        self.assertEqual(summarize([("input", 1, 1), ("colon", 1, 1), ("reject", 1, 0)])["xml_qnames"], 1)

    def test_base64url_prefix_blocks_include_avx_tail_once(self):
        events = [("avx_input", 1, 84), ("avx_tail", 1, 20), ("avx32", 2, 64),
                  ("prefix", 2, 42), ("consumed", 2, 39), ("remainder", 2, 3),
                  ("prefix16", 1, 16), ("prefix4", 5, 20)]
        def summarize(data):
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes",
                        [("a", "ordinary", "read", "outer", "inner", "parent", "encode." + op, n, b)
                         for op, n, b in data])
            work.summarize(self.out)
            row, = corpus.read(self.out / "base64url-blocks.csv")
            return row
        r = summarize(events)
        self.assertEqual((r["prefix_bytes"], r["prefix_consumed"], r["groups4"], r["stored_bytes"]),
                         ("106", "103", "5", "75"))
        for i in range(len(events)):
            with self.assertRaises(ValueError, msg=events[i]):
                summarize(events[:i] + events[i+1:])
        for i, size in ((0, 76), (1, 19), (2, 63), (3, 38), (4, 37), (5, 9), (6, 8), (7, 16)):
            with self.assertRaises(ValueError):
                summarize(events[:i] + [(*events[i][:-1], size)] + events[i+1:])
        with self.assertRaises(ValueError):
            summarize([("strict16", 1, 16)])
        self.assertEqual(summarize([("prefix", 1, 8), ("consumed", 1, 7), ("remainder", 1, 3),
                                    ("prefix4", 1, 4)])["stored_bytes"], "3")

    def test_variable_hls_storage_includes_direct_base64url_writes(self):
        events = [("input", 4, 111), ("token", 3, 60), ("indexed", 1, 31), ("table", 1, 34),
                  ("head", 2, 4), ("literal", 2, 6), ("tail", 2, 2), ("packed", 2, 27),
                  ("blocks", 2, 32), ("remainder", 2, 4), ("body", 2, 44),
                  ("left_short", 1, 5), ("left_empty", 1, 0), ("right_empty", 1, 0), ("right_long", 1, 12)]
        key = ("a", "ordinary", "read")
        who = "hls_packed_store_variable"
        def summarize(data, calls=4, copies=4, size=17, empty=2):
            corpus.save(self.out / "calls.csv", "fixture storage phase function callee calls",
                        [(*key, "hls_packed_store", who, calls)])
            events = [("split." + k, n, b) for k, n, b in data]
            events.extend([("encode.strict16", 2, 32), ("encode.strict4", 1, 4)])
            events.extend([("transfer.memcpy", copies, size), ("size.empty", empty, 0),
                           ("size.small", 2, size)])
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes "
                        "module pc site call_site parent_id path",
                        [(*key, who, who, "hls_packed_store", op, n, b, "lib", "d", "", "", 1, who)
                         for op, n, b in events])
            return work.summarize(self.out)

        result = summarize(events)
        self.assertEqual((result["token_reads"], result["token_input_bytes"], result["token_stored_bytes"]),
                         (3, 60, 27))
        token, = corpus.read(self.out / "hls-url-tokens.csv")
        layout, = corpus.read(self.out / "hls-variable-storage.csv")
        self.assertEqual((token["owner"], token["alphabet"], token["accepted_bytes"], token["rejected_bytes"],
                          token["stored_bytes"]), (who, "base64url", "36", "24", "27"))
        self.assertEqual((layout["rows"], layout["written"], layout["invalid_layout"], layout["invalid_token"],
                          layout["copied_bytes"], layout["body_bytes"]), ("4", "2", "1", "1", "17", "44"))
        for i in range(len(events)):
            with self.assertRaises(ValueError, msg=events[i]):
                summarize(events[:i] + events[i+1:])
        for changed in (dict(calls=3), dict(copies=2), dict(size=18), dict(empty=3)):
            with self.assertRaises(ValueError):
                summarize(events, **changed)
        for i, size in ((1, 61), (4, 5), (7, 24), (8, 24), (9, 8), (10, 55), (11, 9), (12, 1), (14, 7)):
            with self.assertRaises(ValueError):
                summarize(events[:i] + [(*events[i][:-1], size)] + events[i+1:])

    def test_hls_token_passes_match_calls_by_alphabet_and_caller(self):
        events = [
            ("observe", "hex", "probe", 3, 80), ("observe", "hex", "lower", 1, 16),
            ("observe", "hex", "upper", 1, 20), ("observe", "hex", "unknown", 1, 44),
            ("observe", "hex", "accepted", 2, 60), ("observe", "hex", "blocks", 2, 48),
            ("observe", "hex", "tail", 2, 12), ("observe", "hex", "rejected", 1, 20),
            ("store", "hex", "write", 1, 18), ("store", "hex", "upper", 1, 18),
            ("store", "hex", "accepted", 1, 18), ("store", "hex", "blocks", 1, 16),
            ("store", "hex", "tail", 1, 2), ("store", "hex", "stored", 1, 9),
            ("store", "base64url", "write", 1, 36), ("store", "base64url", "accepted", 1, 36),
            ("store", "base64url", "blocks", 1, 32), ("store", "base64url", "tail", 1, 4),
            ("store", "base64url", "stored", 1, 27)]
        calls = [("observe", 3), ("store", 2)]

        def summarize(data, edges):
            corpus.save(self.out / "calls.csv", "fixture storage phase function callee calls",
                        [("a", "packed", "read", "hls_packed_" + caller, "hls_packed_token_read", n)
                         for caller, n in edges])
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes",
                        [("a", "packed", "read", "hls_packed_token_read", "hls_packed_token_read",
                          "hls_packed_" + caller, "token." + alphabet + "." + op, n, b)
                         for caller, alphabet, op, n, b in data] +
                        [("a", "packed", "read", "reader", "encode", "store", "encode." + op, n, b)
                         for op, n, b in [("strict16", 2, 32), ("strict4", 1, 4)]])
            return work.summarize(self.out)

        totals = summarize(events, calls)
        self.assertEqual((totals["token_reads"], totals["token_input_bytes"], totals["token_stored_bytes"]),
                         (5, 134, 36))
        rows = corpus.read(self.out / "hls-url-tokens.csv")
        self.assertEqual([(r["caller"], r["alphabet"], r["blocks16"], r["tail_bytes"], r["rejected"])
                          for r in rows], [("hls_packed_observe", "hex", "3", "12", "1"),
                                         ("hls_packed_store", "base64url", "2", "4", "0"),
                                         ("hls_packed_store", "hex", "1", "2", "0")])
        for i in range(len(events)):
            with self.assertRaises(ValueError, msg=events[i]):
                summarize(events[:i] + events[i+1:], calls)
        for edges in ([], [("store", 3), ("observe", 2)], [("observe", 5)]):
            with self.assertRaises(ValueError):
                summarize(events, edges)
        with self.assertRaises(ValueError):
            summarize([], calls)
        for op, size in (("bad", 0), ("lower", 16), ("probe", 16), ("stored", 1)):
            with self.assertRaises(ValueError):
                summarize(events + [("store", "base64url", op, 1, size)], calls)
        for i, size in ((2, 22), (5, 40), (12, 4), (13, 10), (18, 28)):
            with self.assertRaises(ValueError):
                summarize(events[:i] + [(*events[i][:-1], size)] + events[i+1:], calls)

    def test_numeric_rules_reconcile_all_fields_and_failed_rows(self):
        def summarize(events):
            probes = [("prefix.short", 8, 18), ("prefix.equal", 8, 18), ("prefix.tail", 8, 18),
                      ("prefix.unused", 8, 0), ("digits.input", 5, 6), ("digits.one", 4, 4),
                      ("digits.unused", 4, 0), ("digits.reject", 1, 2), ("digits.checked", 4, 4)]
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes",
                        [("a", "packed", "read", "outer", "inner", "parent", "rule." + op, n, b)
                         for op, n, b in events] +
                        [("a", "packed", "read", "outer", "child", "mpd_url_numeric_next", op, n, b)
                         for op, n, b in probes if len(events) > 2])
            return work.summarize(self.out)

        # Two complete rows, then a short literal, missing digits, failed prediction and extra byte.
        data = [("input", 6, 28), ("leading", 5, 15), ("literal", 3, 3), ("number", 4, 4),
                ("train", 1, 1), ("linear", 2, 2), ("wrong_value", 1, 1),
                ("updated", 1, 5), ("single", 1, 5), ("head", 2, 6), ("text", 2, 8),
                ("short", 1, 2), ("missing", 1, 2), ("mismatch", 1, 1), ("extra", 1, 1)]
        result = summarize(data)
        self.assertEqual((result["numeric_rows"], result["numeric_steady"], result["numeric_rejected"]), (6, 1, 4))
        record, = corpus.read(self.out / "numeric-rules.csv")
        self.assertEqual((record["digits"], record["literal_bytes"], record["remaining_bytes"]), ("4", "18", "6"))
        for i in range(len(data)):
            with self.subTest(missing=data[i]), self.assertRaises(ValueError):
                summarize(data[:i] + data[i+1:])
        for op, value in (("number", 7), ("linear", 1), ("input", 27), ("text", 11), ("head", 9)):
            with self.subTest(counter=op), self.assertRaises(ValueError):
                summarize([(k, n, value if k == op else b) for k, n, b in data])
        self.assertEqual(summarize([("input", 1, 0), ("invalid", 1, 0)])["numeric_rejected"], 1)

    def test_numeric_rule_calls_match_independent_prefix_and_digit_probes(self):
        prefix = ("a", "packed", "read")
        key = (*prefix, "owner", "mpd_url_numeric_next", "parent", "rule")
        literal = (*prefix, "outer", "inner", "mpd_url_numeric_next", "prefix")
        number = (*prefix, "outer", "inner", "mpd_url_numeric_next", "digits")
        data = {
            key: Counter(leading=2, literal=1, leading_bytes=6, literal_bytes=1, different=1, number=1,
                         number_bytes=3, missing=1),
            literal: Counter(equal=3, equal_bytes=7, tail_diff=1),
            number: Counter(short=1, short_bytes=3, reject=1),
        }
        work.check_numeric_calls(data)
        for k in data:
            with self.subTest(missing=k), self.assertRaises(ValueError):
                work.check_numeric_calls({other: value for other, value in data.items() if other != k})
            for name in data[k]:
                with self.subTest(field=name), self.assertRaises(ValueError):
                    work.check_numeric_calls({**data, k: data[k] + Counter({name: 1})})

    def test_numeric_fields_reconcile_widths_and_unconsumed_digits(self):
        def summarize(events):
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes",
                        [("a", "ordinary", "read", "outer", "inner", "parent", "digits." + op, n, b)
                         for op, n, b in events])
            return work.summarize(self.out)

        data = [("input", 5, 76), ("reject", 1, 16), ("one", 1, 1), ("short", 1, 5),
                ("long", 1, 19), ("full", 1, 20), ("unused", 4, 15), ("checked", 4, 45)]
        result = summarize(data)
        self.assertEqual((result["numeric_fields"], result["numeric_digits"], result["numeric_checked_digits"]),
                         (4, 45, 45))
        for i in range(len(data)):
            with self.subTest(missing=data[i]), self.assertRaises(ValueError):
                summarize(data[:i] + data[i+1:])
        for checked in [0, 46]:
            with self.assertRaises(ValueError):
                summarize(data[:-1] + [("checked", 4, checked)])
        self.assertEqual(summarize(data[:-1] + [("checked", 4, 1)])["numeric_checked_digits"], 1)
        self.assertEqual(summarize([("input", 1, 0), ("reject", 1, 0)])["numeric_fields"], 0)

    def test_affix_scans_reconcile_matching_and_unused_ranges(self):
        events = [("empty", 1, 0), ("short", 1, 5), ("long", 2, 50), ("vector", 3, 48),
                  ("equal", 2, 32), ("block_diff", 1, 7), ("ahead", 1, 8),
                  ("tail", 3, 4), ("tail_diff", 1, 3), ("unused", 4, 3)]

        def summarize(data):
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes",
                        [("a", "ordinary", "read", "outer", "inner", "parent", direction + "." + op, n, b)
                         for direction in ("prefix", "suffix") for op, n, b in data])
            return work.summarize(self.out)

        result = summarize(events)
        self.assertEqual((result["affix_scans"], result["affix_scalar_bytes"]), (8, 8))
        rows = corpus.read(self.out / "affixes.csv")
        self.assertEqual([r["direction"] for r in rows], ["prefix", "suffix"])
        for r in rows:
            self.assertEqual((r["limit_bytes"], r["matched_bytes"], r["loaded_bytes"]), ("55", "42", "52"))
        for i in range(len(events)):
            with self.subTest(missing=events[i]), self.assertRaisesRegex(ValueError, "affix scan"):
                summarize(events[:i] + events[i+1:])
        for i, size in [(0, 1), (1, 16), (4, 30), (5, 6), (6, 9), (7, 5), (8, 5), (9, 2)]:
            with self.subTest(index=i, size=size), self.assertRaisesRegex(ValueError, "affix scan"):
                summarize(events[:i] + [(*events[i][:2], size)] + events[i+1:])
        scalar = [("long", 1, 30), ("tail", 1, 30), ("equal", 1, 30), ("unused", 1, 0)]
        self.assertEqual(summarize(scalar)["affix_scalar_bytes"], 60)

    def test_cache_lookups_match_depths_and_first_difference(self):
        events = [("lookup", 4, 10), ("hit", 2, 3), ("miss", 2, 3), ("length", 1, 0), ("pointer", 1, 19),
                  ("short", 2, 13), ("long", 2, 38), ("equal", 1, 21), ("prefix", 3, 19),
                  ("first", 1, 4), ("middle", 1, 17), ("last", 1, 9)]

        def summarize(data):
            corpus.save(self.out / "work.csv", "fixture storage phase owner function caller operation count bytes",
                        [("a", "ordinary", "read", "outer", "inner", "parent", "cache." + op, n, b)
                         for op, n, b in data])
            return work.summarize(self.out)

        result = summarize(events)
        self.assertEqual((result["cache_lookups"], result["cache_hits"], result["cache_comparisons"]), (4, 2, 4))
        row, = corpus.read(self.out / "url-cache.csv")
        self.assertEqual((row["probes"], row["input_bytes"], row["common_prefix_bytes"]), ("6", "51", "19"))
        for i in range(len(events)):
            with self.subTest(missing=events[i]), self.assertRaisesRegex(ValueError, "URL cache"):
                summarize(events[:i] + events[i+1:])
        for i, size in [(0, 5), (0, 12), (1, 1), (2, 9), (3, 1), (4, 0), (5, 31), (6, 31), (8, 15), (8, 20)]:
            with self.subTest(index=i, size=size), self.assertRaisesRegex(ValueError, "URL cache"):
                summarize(events[:i] + [(*events[i][:2], size)] + events[i+1:])
        self.assertEqual(summarize([("lookup", 1, 0), ("miss", 1, 0)])["cache_comparisons"], 0)

    def test_incomplete_profiles_and_malformed_batches(self):
        batches = [["batch", "read", "2", "100", "99"]] * corpus.SAMPLES
        samples = [["pc", "parse", "module", "a", "", "0", "", "0", "", "0"]] * 32
        self.assertEqual(corpus.batch_result(batches + samples, "a", "read", True)[:2], (50, 49.5))
        for invalid in [batches, batches + samples[1:], batches[1:] + samples,
                        batches + samples[1:] + [["pc", "outside-batch", "module", "a", "", "0", "", "0", "", "0"]],
                        batches + samples + [["pc", "parse", "module", "a", "free", "0", "", "0", "", "0"]],
                        batches + samples + [["pc", "parse", "module", "a", "invalid", "4", "", "0", "", "0"]],
                        batches + samples + [["pc", "parse", "module", "a", "", "0", "parser", "0", "", "0"]],
                        batches + samples + [["pc", "parse", "module", "a", "", "0", "unknown", "5", "", "0"]],
                        [["batch", "write", "2", "100", "99"]] + batches[1:] + samples,
                        [["batch", "read", "1", "100", "99"]] + batches[1:] + samples,
                        [["batch", "read", "2", "100", "0"]] + batches[1:] + samples]:
            with self.assertRaises(ValueError):
                corpus.batch_result(invalid, "a", "read", True)

    def test_history_samples_keep_both_returns(self):
        batches = [["batch", "read", "2", "100", "99"]] * corpus.SAMPLES
        api = "mpd_hls_read_prepared_packed_media_source_with_context_utf8"
        pc = ["pc", "hls-history-read", "libc", "a", "fread", "12", "driver", "15", api, "20"]
        def verify(row):
            return corpus.batch_result(batches + [row] * 32, "a", "read", True)[3][0]
        self.assertEqual(verify(pc), pc)
        for i, bad in [(1, "read"), (1, "outside-batch"), (8, ""), (8, "wrong"), (9, "0"), (9, "-2")]:
            with self.subTest(field=i, bad=bad), self.assertRaises(ValueError):
                verify(pc[:i] + [bad] + pc[i + 1:])
        with self.assertRaises(ValueError):
            verify(pc[:-2])

    def test_history_callback_ownership_and_unsampled_reads(self):
        api = "mpd_hls_prepare_packed_media_source_utf8"
        other = "mpd_hls_read_prepared_packed_media_source_utf8"
        base = dict(fixture="a", storage="ordinary", samples="4", phase="hls-history-read", boundary="snapshot")
        event = dict(base, history_api=api, history_return="20")
        owner = dict(base, owner="sample_history_at", operation="fread", estimated_ns="30", record="1")
        calls = {32: (30, ("prepared.o", "next_source_block"), None)}
        symbols = {30: ("source", "next_source_block", "0x10", [("next_source_block", "reader.h:9")])}
        def counter(entry, op, n, size):
            return dict(fixture="a", storage="ordinary", phase="hls-delta-seed", operation="history." + op,
                        count=str(n), bytes=str(size), path=f"start > {entry} > next_source_block", parent_id="3")
        evidence = [counter(api, "request", 2, 40), counter(api, "sequential", 2, 40),
                    counter(other, "request", 1, 25), counter(other, "backward", 1, 18)]
        def run(sample=event, work=evidence, sites=calls):
            return callers.history_report(self.out, [sample], [owner], sites, symbols, work)
        result = run()
        self.assertEqual(result["requests"], 3)
        self.assertEqual(result["samples"], 4)
        self.assertEqual(result["read_bytes"], 58)
        self.assertEqual(result["unsampled"], 1)
        table = corpus.read(self.out / "history-callbacks.csv")
        self.assertEqual([(r["api"], r["samples"]) for r in table], [(api, "4"), (other, "0")])
        site, = corpus.read(self.out / "history-sites.csv")
        self.assertEqual((site["status"], site["owner"], site["site"]), ("indirect", "next_source_block", "reader.h:9"))
        run(sites={})
        self.assertEqual(corpus.read(self.out / "history-sites.csv")[0]["status"], "unknown")
        for bad in [dict(event, history_api=other), dict(event, history_return="0"), dict(event, boundary="prepared")]:
            with self.assertRaisesRegex(ValueError, "history"):
                run(bad)
        for bad in (evidence[:-1], [dict(evidence[0], count="1"), *evidence[1:]],
                    [dict(evidence[0], bytes="38"), *evidence[1:]]):
            with self.assertRaisesRegex(ValueError, "history"):
                run(work=bad)

    def test_external_transfer_counts_and_bytes_stay_separate(self):
        columns = "fixture storage phase owner function caller module pc site call_site operation count bytes parent_id path"
        def summarize(events):
            corpus.save(self.out / "work.csv", columns, [
                ("a", "ordinary", "parse", "owner", "leaf", "parent", "lib", pc, "a:5", "b:2",
                 op, count, size, "2", "root > owner") for pc, op, count, size in events])
            return work.summarize(self.out)
        events = [("24", "transfer.memcpy", 10, 1000), ("25", "transfer.memmove", 1, 0),
                  ("26", "transfer.memset", 3, 300), ("24", "size.empty", 1, 0),
                  ("24", "size.small", 2, 20), ("24", "size.medium", 5, 200),
                  ("24", "size.large", 1, 80), ("24", "size.bulk", 1, 700),
                  ("25", "size.empty", 1, 0), ("26", "size.large", 3, 300)]
        report = summarize(events)
        self.assertEqual(report["transfer_bytes"], {"memcpy": 1000, "memmove": 0, "memset": 300})
        self.assertEqual((report["transfer_calls"], report["empty_transfers"]), (14, 2))
        records = corpus.read(self.out / "transfers.csv")
        self.assertEqual(sum(int(r["calls"]) for r in records), 14)
        self.assertEqual({r["caller"] for r in records}, {"parent"})
        self.assertEqual((records[0]["empty"], records[0]["bulk_bytes"]), ("1", "700"))
        with self.assertRaisesRegex(ValueError, "unknown memory operation"):
            summarize([("24", "transfer.unknown", 1, 0)])
        for bad in [("26", "size.large", 3, 301), ("26", "size.large", 2, 300),
                    ("26", "size.medium", 3, 300), ("24", "size.large", 3, 300)]:
            with self.subTest(bad=bad), self.assertRaisesRegex(ValueError, "transfer size"):
                summarize(events[:-1]+[bad])

    def test_paths_retain_all_callers_and_reject_cross_process_links(self):
        root = dict(fixture="a", storage="ordinary", phase="read", id=1, parent_id=0, operation="call")
        child = dict(root, id=2, parent_id=1)
        leaf = dict(root, id=3, parent_id=2, operation="xml.input")
        self.assertEqual(list(work.call_paths([leaf, child, root])),
                         [(leaf, [root, child]), (child, [root]), (root, [])])
        for bad in (dict(root, phase="other"), dict(root, fixture="b"), dict(root, storage="packed"),
                    dict(root, parent_id=2), dict(root, parent_id=1), dict(root, operation="xml.input"), child):
            with self.assertRaises(ValueError):
                list(work.call_paths([leaf, child, bad]))

    def test_dash_sizing_separates_retries_from_xml_work(self):
        source = self.out / "doc"
        source.write_bytes(b"0123456789")
        rows = {"a.mpd": (("a.mpd", source), (), ""), "b.m3u8": (("b.m3u8", ""), (), "")}
        corpus.save(self.out / "utf8-validation.csv",
                    "fixture storage phase kind calls input_bytes remaining_bytes",
                    [("a.mpd", "ordinary", "dash-read", "xml", 4, 40, 2),
                     ("a.mpd", "ordinary", "dash_snapshot", "xml", 1, 10, 0)])
        def summarize(attempts, names, catalog):
            calls = [("dash-read", "mpd_dash_read_utf8", attempts),
                     ("dash-read", "dash_resolve_document_xml_names", names),
                     ("dash-read", "dash_catalog_document", catalog),
                     ("dash-count-tokens", "mpd_scan_dash_xml_utf8_resume", 3)]
            corpus.save(self.out / "calls.csv", "fixture storage phase callee calls",
                        [("a.mpd", "ordinary", *r) for r in calls if r[-1]])
            return work.dash_sizing(self.out, rows)
        self.assertEqual(summarize(4, 2, 1),
                         dict(dash_retries=3, dash_resubmitted_bytes=30, dash_unassigned_retries=0))
        r, = corpus.read(self.out / "dash-sizing.csv")
        self.assertEqual((r["before_names"], r["before_catalog"], r["count_chunks"]), ("2", "1", "3"))
        self.assertEqual((r["xml_calls"], r["xml_input_bytes"], r["xml_consumed_bytes"]), ("4", "40", "38"))
        self.assertEqual(summarize(4, 0, 1)["dash_unassigned_retries"], 3)
        for args in [(0, 0, 0), (1, 1, 1), (2, 3, 1), (4, 2, 2)]:
            with self.assertRaisesRegex(ValueError, "inconsistent DASH"):
                summarize(*args)
        rows["c.mpd"] = rows["a.mpd"]
        with self.assertRaisesRegex(ValueError, "coverage"):
            summarize(4, 2, 1)

    def test_trace_coverage_requires_packed_and_previous_inputs(self):
        rows = {"main": (("main", "file"), (), ""), "delta": (("delta", "now", "prior"), (), "")}
        all_cases = [("main", "ordinary"), ("main", "packed"), ("delta", "ordinary")]
        for key in ("work", "calls", "history-reads"):
            corpus.save(self.out / (key + ".csv"), "fixture storage",
                        all_cases[-1:] if key == "history-reads" else all_cases)
        self.assertEqual(work.check_coverage(self.out, rows, {"main"}), {"workloads": 3, "histories": 1})
        with self.assertRaisesRegex(ValueError, "calls coverage"):
            work.check_coverage(self.out, rows, set())
        corpus.save(self.out / "history-reads.csv", "fixture storage", [])
        with self.assertRaisesRegex(ValueError, "history-reads coverage"):
            work.check_coverage(self.out, rows, {"main"})

    def test_call_path_text_preserves_the_inline_leaf(self):
        columns = "fixture storage phase operation module pc target address id parent_id count bytes"
        records = [("call", "bench", "1", "lib", "a", 1, 0, 1, 0),
                   ("call", "lib", "b", "lib", "c", 2, 1, 2, 0),
                   ("transfer.memcpy", "lib", "d", "", "0", 3, 2, 5, 25),
                   ("size.small", "lib", "d", "", "0", 4, 2, 5, 25)]
        corpus.save(self.out / "work-raw.csv", columns, [("f", "packed", "read", *r) for r in records])
        symbols = {1: [("read", "main:1")], 11: [("outer", "api:2")], 13: [("copy", "x:5"), ("inner", "x:4")]}
        with patch.object(work, "lookup", return_value=symbols), patch.object(
                work, "functions", return_value={10: ("outer", b"xx"), 12: ("inner", b"yy")}):
            self.assertEqual(work.trace(self.out, "lib"), (2, 2))
        work.summarize(self.out)
        row, = corpus.read(self.out / "transfers.csv")
        self.assertEqual((row["path"], row["function"], row["caller"], row["parent_id"]),
                         ("read > outer > inner", "copy", "inner", "2"))


class ComparisonTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.compare = runpy.run_path(str(Path(__file__).with_name("compare-native.py")))

    @staticmethod
    def candidate_fixture(out, changed=None):
        corpus.save(out / "manifest-coverage.csv", "fixture status input_sha256",
                    [("a", "matched", "changed" if changed == "content" else "same")])
        corpus.save(out / "memory.csv", "fixture workload candidate_phase candidate_peak candidate_workspace "
                    "candidate_source candidate_source_peak candidate_workspace_peak candidate_growth_calls candidate_rss",
                    [("a", "dash", "parse", 25 if changed == "peak" else 24, 20, 4, 4, 20, 0, 100)])
        value = 50 if changed == "time" else 100
        corpus.save(out / "manifests.csv",
                    "fixture storage status workload timing baseline_peak candidate_peak baseline_workspace "
                    "candidate_workspace baseline_rss candidate_rss baseline_ns candidate_ns baseline_cpu_ns candidate_cpu_ns",
                    [["a", out.name, "pass", "dash", "pass", 24, 25 if changed == "peak" else 24,
                      20, 20, 100, 100, 100, value, 100, value]])
        corpus.save(out / "comparison.csv", "fixture status candidate_ns candidate_cpu_ns accepted",
                    [("a", "pass", value, value, 5)])
        corpus.save(out / "series.csv", "fixture series cpu decision verdict_after_series candidate_ns candidate_cpu_ns",
                    [("a", 1, 0, "pass", "pass", value, value)])

    def test_runner_is_built_once_per_report_and_checked_on_every_copy(self):
        run = self.compare["run_report"]
        built = []

        def build(path, cc, batch_ms, *, retry_batches):
            built.append((cc, batch_ms, retry_batches))
            path.write_bytes(bytes([len(built)]))
            path.chmod(0o700)

        def execute(args):
            path = args.output / "bench"
            args.benchmark.install(path, "clang", 1, 21)
            self.candidate_fixture(args.output)
            return dict(status="pass", storage=args.storage, fixtures=1, coverage={"matched": 1}, urls={}, targets={}, required_speedups=[],
                        sha256={"runner": corpus.digest(path)}, boundary="snapshot", memory_only=False,
                        batch_ms=1, retry_batches=21, interleave=True, spread_rounds=True, jobs=1,
                        retry_window=12, rotate_rounds=True, rotation_cpus=[], max_attempts=25, confirm_noisy=False, groups={"all": {}},
                        problems={}, memory_growth={})

        with tempfile.TemporaryDirectory() as folder, patch.dict(run.__globals__, compare=execute, build_runner=build), \
                patch("sys.stdout", io.StringIO()):
            for index in (1, 2):
                root = Path(folder) / str(index)
                result = run(argparse.Namespace(baseline="last", reference="original", storage="both",
                                                require_faster_on=[], reference_faster_on=[], output=root))
                self.assertEqual(result["status"], "pass")
                self.assertEqual(result["candidate_repeats"], {"stable": 2})
                copies = list(root.rglob("bench"))
                self.assertEqual(len(copies), 4)
                self.assertEqual(len({p.stat().st_ino for p in copies}), 4)
                self.assertTrue(all(p.read_bytes() == bytes([index]) and p.stat().st_mode & 0o100 for p in copies))
                self.assertEqual(built, [("clang", 1, 21)] * index)
            snapshot = self.compare["Benchmark"]()
            source = root / "initial"
            snapshot.install(source, "clang", 1, 21)
            for options in (("other", 1, 21), ("clang", 3, 21), ("clang", 1, 7)):
                with self.assertRaisesRegex(ValueError, "settings changed"):
                    snapshot.install(root / "wrong", *options)
            source.write_bytes(b"changed")
            with self.assertRaisesRegex(ValueError, "executable changed"):
                snapshot.install(root / "changed", "clang", 1, 21)

    def test_identical_inputs_keep_all_measurements_and_separate_history(self):
        self.out = Path(self.enterContext(tempfile.TemporaryDirectory()))
        audit = self.compare["identical_inputs"]
        keys = ["one.mpd", "two.mpd", "three.mpd", "a.m3u8", "b.m3u8", "c.m3u8"]
        hashes = [("a",)] * 4 + [("a", "b"), ("a", "c")]
        rows = {name: ((name,), key, "same") for name, key in zip(keys, hashes, strict=True)}
        memory = {side: {name: {"workload": "read", "source": 10, "peak": 50, "rss": 1024 + i}
                         for i, name in enumerate(keys)} for side in ("baseline", "candidate")}
        times = {name: dict(status="pass", control_ns=100, candidate_ns=101, control_cpu_ns=100,
                            candidate_cpu_ns=101, change_pct=1.0, cpu_change_pct=1.0) for name in keys}
        def verify(measured=True):
            return audit(self.out, rows, memory, times if measured else {})
        self.assertEqual(verify(), {"stable": 1})
        times["two.mpd"]["candidate_cpu_ns"] = 115
        self.assertEqual(verify(), {"shifted": 1})
        data = corpus.read(self.out / "identical-inputs.csv")
        self.assertEqual([r["fixture"] for r in data], keys[:3])
        self.assertEqual({r["anchor"] for r in data}, {"one.mpd"})
        self.assertEqual({r["candidate_span_pct"] for r in data}, {"0.0"})
        self.assertAlmostEqual(float(data[0]["candidate_cpu_span_pct"]), 200 * 14 / 216)
        times["two.mpd"]["status"] = "slowdown"
        self.assertEqual(verify(), {"disagreement": 1})
        times["one.mpd"] = dict(status="inconclusive")
        self.assertEqual(verify(), {"inconclusive": 1})
        data = corpus.read(self.out / "identical-inputs.csv")
        self.assertFalse(any(r["candidate_cpu_span_pct"] for r in data))
        self.assertEqual([r["timing"] for r in data], ["inconclusive", "slowdown", "pass"])
        self.assertEqual(verify(False), {"not_measured": 1})
        self.assertFalse(any(r["timing"] for r in corpus.read(self.out / "identical-inputs.csv")))
        for field in ("workload", "source", "peak"):
            item = memory["candidate"]["one.mpd"]
            original = item[field]
            item[field] = "changed"
            with self.assertRaises(ValueError):
                verify()
            item[field] = original
        rows["two.mpd"] = ((), ("a",), "different")
        with self.assertRaises(ValueError):
            verify()

    def test_candidate_clocks_separate_shared_cpu_shifts_from_missing_votes(self):
        def core(*values):
            return ([dict(candidate_ns=t, candidate_cpu_ns=c) for t, c in values], 0)

        left = {0: core((90, 90), (110, 110)), 1: core((100, 100)), 2: core((100, 100))}
        right = {0: core((100, 100)), 1: core((110, 100)), 2: core((90, 110))}
        rows = []
        compare = self.compare["candidate_cores"]
        self.assertEqual(compare(rows, "x", "ordinary", "stable", left, right), "mixed")
        self.assertEqual([(r[2], r[3], r[-1]) for r in rows],
                         [(0, "stable", ""), (1, "shifted", "elapsed"), (2, "shifted", "both")])
        self.assertEqual(rows[0][4:11], (2, 1, 0, 0, 100, 100, 0.0))
        self.assertEqual(compare([], "x", "packed", "shifted", left, {1: right[1]}), "shifted")
        self.assertEqual(compare([], "x", "packed", "shifted", left, {0: right[0]}), "stable")
        self.assertEqual(compare([], "x", "packed", "stable", left, {3: right[0]}), "no_overlap")
        clocks = self.compare["repeat_clocks"]
        self.assertEqual(clocks((197, 203), (203, 197))[-1], "")
        self.assertEqual(clocks((197, 203), (203, 196))[-1], "thread")

    def test_repeated_candidate_checks_memory_and_both_clocks_by_manifest(self):
        repeat = self.compare["candidate_repeats"]
        with tempfile.TemporaryDirectory() as folder:
            out = Path(folder)
            for label in ("step", "reference"):
                base = out / label
                base.mkdir()
                corpus.save(base / "manifest-coverage.csv", "fixture status",
                            [("a", "matched"), ("b", "unselected"), ("c", "matched"), ("d", "matched")])
                fields = "fixture workload candidate_phase candidate_peak candidate_workspace candidate_source " \
                         "candidate_source_peak candidate_workspace_peak candidate_growth_calls candidate_rss"
                memory = [(k, "hls", "phase", 9, 8, 1, 1, 8, 0, 100 if label == "step" else 140)
                          for k in ("a", "c", "d")]
                corpus.save(base / "memory.csv", fields, memory if label == "step" else reversed(memory))
                step = label == "step"
                times = [("a", "pass", 100, 100 if step else 109, 5),
                         ("c", "inconclusive" if step else "pass", 90, 90, 5),
                         ("d", "pass" if step else "slowdown", 99, 99, 5 if step else 10)]
                timing = "fixture status candidate_ns candidate_cpu_ns accepted"
                corpus.save(base / "comparison.csv", timing, times)
                series_fields = "fixture series cpu decision verdict_after_series candidate_ns candidate_cpu_ns"
                samples = [("a", 1, 2, "unstable_controls", "inconclusive", 120, 117),
                           ("a", 2, 1 if step else 3, "pass", "pass", 100, 100 if step else 109),
                           ("c", 1, 0, "slow" if step else "pass", times[1][1], 90, 90),
                           ("d", 1, 10, "pass" if step else "slow", "pass" if step else "inconclusive", 99, 99)]
                if not step:
                    samples.append(("d", 2, 2, "slow", "slowdown", 99, 99))
                corpus.save(base / "series.csv", series_fields, samples)
            stats = repeat(out, "ordinary", False, 3)
            self.assertEqual(stats, dict(shifted=1, stable=1, inconclusive=1, unselected=1))
            a, b, c, d = corpus.read(out / "candidate-repeats.csv")
            self.assertEqual((a["step_rss"], a["reference_rss"], a["status"]), ("100", "140", "shifted"))
            self.assertAlmostEqual(float(a["cpu_span_pct"]), schedule.drift(100, 109))
            self.assertEqual((b["status"], b["step_ns"]), ("unselected", ""))
            self.assertEqual((c["status"], c["span_pct"]), ("inconclusive", ""))
            self.assertEqual((d["step_timing"], d["reference_timing"], d["status"]), ("pass", "slowdown", "stable"))
            self.assertEqual((a["step_cpus"], a["reference_cpus"], a["placement"]), ("1", "3", "different"))
            self.assertEqual((a["step_noisy"], a["reference_noisy"]), ("1", "1"))
            self.assertEqual((b["placement"], c["placement"]), ("", "inconclusive"))
            self.assertEqual((d["step_cpus"], d["reference_cpus"], d["placement"]), ("10", "2 10", "multiple"))
            cores = corpus.read(out / "candidate-cores.csv")
            self.assertEqual([(r["fixture"], r["cpu"], r["status"]) for r in cores], [
                ("a", "1", "step_only"), ("a", "2", "no_votes"), ("a", "3", "reference_only"),
                ("b", "", "unselected"), ("c", "0", "inconclusive"),
                ("d", "2", "reference_only"), ("d", "10", "stable")])
            self.assertEqual([cores[1][k] for k in ("step_noisy", "reference_noisy", "step_ns", "reference_ns")],
                             ["1", "1", "", ""])
            self.assertFalse(any(r["span_pct"] for r in cores[:-1]))
            self.assertEqual((cores[-1]["step_votes"], cores[-1]["reference_votes"], cores[-1]["span_pct"]),
                             ("1", "1", "0.0"))
            summary = corpus.read(out / "candidate-placement.csv")
            self.assertEqual({(r["placement"], r["status"], r["shared"], r["clocks"]) for r in summary}, {
                ("different", "shifted", "no_overlap", "thread"), ("", "unselected", "", ""),
                ("inconclusive", "inconclusive", "", ""), ("multiple", "stable", "stable", "")})
            self.assertEqual(sum(int(r["fixtures"]) for r in summary), 4)
            for bad in (samples[:-1], samples[1:], samples + samples[-1:],
                        [(*samples[0][:2], -1, *samples[0][3:]), *samples[1:]],
                        [samples[0], (*samples[1][:-1], 100), *samples[2:]]):
                corpus.save(base / "series.csv", series_fields, bad)
                with self.assertRaises(ValueError):
                    repeat(out, "ordinary", False, 3)
            corpus.save(base / "series.csv", series_fields, samples)
            for bad in (times[:2], times + times[:1], [("a", "pass", 0, 1, 5), *times[1:]],
                        [("a", "pass", 1, "nan", 5), *times[1:]], [("a", "invalid", 1, 1, 5), *times[1:]]):
                corpus.save(base / "comparison.csv", timing, bad)
                with self.assertRaises(ValueError):
                    repeat(out, "packed", False, 3)
            self.assertEqual(repeat(out, "packed", True, 3), dict(not_measured=3, unselected=1))
            self.assertFalse(any(r["placement"] for r in corpus.read(out / "candidate-repeats.csv")))
            self.assertEqual(Counter(r["status"] for r in corpus.read(out / "candidate-cores.csv")),
                             Counter(not_measured=3, unselected=1))
            self.assertFalse(any(r["cpu"] or r["span_pct"] for r in corpus.read(out / "candidate-cores.csv")))
            for bad in (memory[1:], memory + memory[:1]):
                corpus.save(base / "memory.csv", fields, bad)
                with self.assertRaises(ValueError):
                    repeat(out, "ordinary", True, 3)
            for i in range(1, 9):
                row = list(memory[0])
                row[i] = "different" if i <= 2 else row[i] + 1
                corpus.save(base / "memory.csv", fields, [row, *memory[1:]])
                with self.assertRaisesRegex(ValueError, "candidate differs"):
                    repeat(out, "ordinary", True, 3)

    def test_reference_checks_both_revisions_and_rejects_changed_inputs(self):
        run = self.compare["run_report"]
        def verify(step="pass", original="pass", mismatch=None):
            seen = []
            def execute(args):
                second = args.baseline == "original"
                seen.append((args.baseline, args.storage))
                names = ["new", "prior"] if second else ["new"]
                self.assertEqual(args.require_faster_on, names)
                if (original if second else step) == "failed":
                    raise ValueError("unavailable")
                changed = mismatch if second else None
                self.candidate_fixture(args.output, changed)
                hashes = dict(baseline=args.baseline, candidate="changed" if changed == "library" else "new")
                return dict(status=original if second else step, storage=args.storage, fixtures=1, coverage={"matched": 1},
                            urls={}, sha256=hashes, boundary="snapshot", memory_only=False, groups={"all": {}},
                            batch_ms=1, retry_batches=21, interleave=True, spread_rounds=True, jobs=1,
                            retry_window=0, rotate_rounds=changed != "schedule", rotation_cpus=[], max_attempts=25, confirm_noisy=False,
                            problems={}, memory_growth={},
                            required_speedups=["target"], targets={"target": ["changed" if changed == "target" else "a"]})
            with tempfile.TemporaryDirectory() as folder, patch.dict(run.__globals__, compare=execute), \
                    patch("sys.stdout", io.StringIO()), patch("sys.stderr", io.StringIO()):
                path = Path(folder) / "comparison"
                result = run(argparse.Namespace(baseline="last", reference="original", storage="both",
                                                require_faster_on=["new"], reference_faster_on=["prior"], output=path))
                self.assertEqual(seen, [(b, m) for b in ("last", "original") for m in ("ordinary", "packed")])
                self.assertTrue(all((path / x / "result.json").exists() for x in ("", "step", "reference")))
                if mismatch == "time":
                    self.assertEqual(result["candidate_repeats"], {"shifted": 2})
                return result["status"]
        for status in ("pass", "inconclusive", "slowdown", "no_speedup", "memory_growth", "failed"):
            self.assertEqual(verify(step=status), status)
            self.assertEqual(verify(original=status), status)
        self.assertEqual(verify("inconclusive", "slowdown"), "slowdown")
        self.assertEqual(verify(mismatch="time"), "pass")
        self.assertEqual(verify(step="slowdown", mismatch="time"), "slowdown")
        for field in ("library", "content", "schedule", "target", "peak"):
            self.assertEqual(verify(mismatch=field), "failed")

    def test_storage_modes_compare_each_build_without_reusing_unstable_times(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.out = Path(directory.name)
        report = self.compare["storage_modes"]
        fields = ("fixture storage status workload timing baseline_peak candidate_peak baseline_workspace "
                  "candidate_workspace baseline_rss candidate_rss baseline_ns candidate_ns baseline_cpu_ns candidate_cpu_ns")
        for mode, packed in (("ordinary", False), ("packed", True)):
            (self.out / mode).mkdir()
            values = [120, 80, 60, 20, 200, 201] if packed else [100, 100, 40, 40, 202, 205]
            corpus.save(self.out / mode / "manifests.csv", fields, [
                ["a", mode, "pass", "packed" if packed else "compact", "pass", *values,
                 *([15, 5, 12, 4] if packed else [10, 10, 10, 8])],
                ["b", mode, "pass", "shared", "inconclusive" if packed else "pass", *values,
                 *([""] * 4 if packed else [10, 10, 10, 8])],
                ["c", mode, "unselected", *([""] * 12)]])
        report(self.out, dict(matched=2, unselected=1), False)
        path = self.out / "storage-modes.csv"
        data = corpus.read(path)
        self.assertEqual(len(data), 6)
        a, b, same, _, absent, _ = data
        self.assertEqual([a[k] for k in ("fixture", "build", "workload", "delta_peak", "delta_workspace", "delta_rss")],
                         ["a", "baseline", "different", "20", "20", "-2"])
        self.assertEqual([b[k] for k in ("build", "workload", "delta_peak", "delta_workspace", "delta_rss")],
                         ["candidate", "different", "-20", "-20", "-4"])
        self.assertEqual([float(r[k]) for r in (a, b) for k in ("change_pct", "cpu_change_pct")],
                         [50, 20, -50, -50])
        self.assertEqual((same["workload"], same["ordinary_timing"], same["packed_timing"]),
                         ("same", "pass", "inconclusive"))
        self.assertEqual((same["change_pct"], same["cpu_change_pct"], same["delta_peak"]), ("", "", "20"))
        self.assertEqual((absent["workload"], absent["delta_peak"], absent["ordinary_peak"]), ("unselected", "", ""))
        packed = self.out / "packed/manifests.csv"
        original = packed.read_text()
        for invalid in [original.replace("b,packed", "a,packed"), original.replace("a,packed", "a,ordinary"),
                        original.replace(",15,5,12,4", ",15,nan,12,4"), original.replace(",15,5,12,4", ",0,5,12,4"),
                        original.replace("c,packed,unselected", "c,packed,pass"), original.split("c,packed")[0]]:
            with self.subTest(case=invalid), self.assertRaises(ValueError):
                packed.write_text(invalid)
                report(self.out, dict(matched=2, unselected=1), False)
        packed.write_text(original)
        for counts, memory_only in [(dict(matched=1, unselected=2), False), (dict(matched=2, unselected=1), True)]:
            with self.assertRaises(ValueError):
                report(self.out, counts, memory_only)

    def test_storage_modes_memory_only_has_no_clock_ratios(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.out = Path(directory.name)
        fields = ("fixture storage status workload timing baseline_peak candidate_peak baseline_workspace "
                  "candidate_workspace baseline_rss candidate_rss")
        for mode in ("ordinary", "packed"):
            (self.out / mode).mkdir()
            corpus.save(self.out / mode / "manifests.csv", fields, [
                ["a", mode, "pass", "shared", "not_measured", 42, 43, 2, 3, 440, 441]])
        self.compare["storage_modes"](self.out, dict(matched=1), True)
        a, b = corpus.read(self.out / "storage-modes.csv")
        self.assertEqual((a["delta_peak"], b["delta_workspace"], b["ordinary_ns"], a["change_pct"]),
                         ("0", "0", "", ""))

    def test_both_modes_fail_closed_and_always_attempt_the_second_mode(self):
        run = self.compare["run_report"]
        def verify(a="pass", b="pass", mismatch=None):
            seen = []
            def execute(args):
                seen.append(args.storage)
                status = a if args.storage == "ordinary" else b
                if status == "failed":
                    raise ValueError("missing fixture")
                row = dict(status=status, fixtures=1, coverage={"matched": 1}, urls={}, sha256={}, boundary="snapshot",
                           targets={}, required_speedups=[], memory_only=False, batch_ms=1, retry_batches=21, interleave=True,
                           spread_rounds=True, retry_window=0, rotate_rounds=True, rotation_cpus=[1, 2], jobs=1,
                           max_attempts=25, confirm_noisy=False, groups={"all": {}},
                           problems={}, memory_growth={})
                inputs = "unchanged"
                if mismatch and args.storage == "packed":
                    if mismatch == "inputs":
                        inputs = "changed"
                    elif mismatch == "sha256":
                        row["sha256"] = {"runner": "changed"}
                    else:
                        row[mismatch] = "changed"
                self.candidate_fixture(args.output)
                (args.output / "manifest-coverage.csv").write_text(inputs)
                return row
            with tempfile.TemporaryDirectory() as folder, patch.dict(run.__globals__, compare=execute), \
                    patch("sys.stdout", io.StringIO()), patch("sys.stderr", io.StringIO()):
                path = Path(folder) / "comparison"
                result = run(argparse.Namespace(storage="both", output=path))
                if mismatch == "sha256":
                    self.assertIn("sha256.runner", result["error"])
                self.assertEqual(seen, ["ordinary", "packed"])
                if result["status"] != "failed":
                    self.assertEqual(len(corpus.read(path / "storage-modes.csv")), 2)
                self.assertTrue(all((path / x / "result.json").exists() for x in ("", *seen)))
                return result["status"]
        for status in ("pass", "inconclusive", "slowdown", "no_speedup", "memory_growth", "failed"):
            self.assertEqual(verify(a=status), status)
            self.assertEqual(verify(b=status), status)
        self.assertEqual(verify("inconclusive", "slowdown"), "slowdown")
        self.assertEqual(verify("pass", "incomplete"), "failed")
        for field in ("inputs", "sha256", "urls", "coverage", "boundary", "targets", "retry_batches", "rotate_rounds",
                      "retry_window", "rotation_cpus"):
            self.assertEqual(verify(mismatch=field), "failed")

    def test_control_clock_overlap_and_zero_values(self):
        rounds = [schedule.timing_round(c) for c in (
            [(100, 100), (100, 100), (120, 120)], [(100, 100), (100, 80), (100, 100)],
            [(120, 100), (100, 80), (100, 100)], [(100, 100), (100, 100), (130, 120)],
            [(100, 100), (100, 100), (100, 100)])]
        result = schedule.quality(rounds)
        self.assertEqual(result, dict(eligible=1, drift_only=1, clock_only=1, both=2, cpu_drift=2,
                                      shared_drift=2, before_gaps=1, after_gaps=2, control_gaps=1))
        with self.assertRaises(ValueError):
            schedule.timing_round([(100, 100), (0, 0), (100, 100)])
        with self.assertRaises(ValueError):
            schedule.quality([dict(rounds[0], accepted=1)])

    def test_grouped_rounds_report_clock_shifts_without_voting(self):
        def good(n):
            return schedule.timing_round([(n, n)] * 3)
        bad = schedule.timing_round([(90, 90), (90, 90), (120, 120)])
        rounds = [good(100), bad, good(102), bad, good(101), bad, good(115), good(112)]
        before = schedule.evaluate(rounds)
        ids, stats = schedule.window_audit(rounds, 25, True)
        self.assertEqual(ids, [1, 1, 1, 1, 1, 2, 2, 3])
        self.assertEqual(stats["first_eligible"], 3)
        self.assertEqual(stats["windows"], 3)
        self.assertEqual(stats["eligible_windows"], 3)
        self.assertAlmostEqual(stats["control_span_pct"], schedule.drift(101, 115))
        self.assertAlmostEqual(stats["control_cpu_span_pct"], stats["control_span_pct"])
        self.assertEqual(schedule.evaluate(rounds), before)
        self.assertEqual(schedule.window_audit(rounds, 25, False)[0], list(range(1, 9)))
        self.assertEqual(schedule.window_audit([bad] * 6, 6, True)[1]["control_span_pct"], "")
        self.assertEqual(schedule.window_audit([good(1)] * 5, 25, True)[1]["control_span_pct"], 0)
        self.assertEqual(schedule.window_audit([bad] * 5 + [good(1)], 6, True)[1]["eligible_windows"], 1)
        for invalid in ([], rounds[:6], rounds + [bad]):
            with self.assertRaises(ValueError):
                schedule.window_audit(invalid, 25, True)

    def test_wide_retry_preserves_original_vote_and_checks_every_extra_round(self):
        def good(n):
            return schedule.timing_round([(100, 100), (n, n), (100, 100)])
        fast, slow = good(100), good(112)
        invalid = schedule.timing_round([(100, 100), (100, 100), (130, 130)])
        for first, last, expected in ((fast, fast, "pass"), (slow, fast, "slow"),
                                      (fast, slow, "window_slow"), (slow, slow, "slow")):
            rounds = [first] * 5 + [last] * 7
            self.assertEqual(schedule.window_audit(rounds, 25, True, 12)[0], [1] * 12)
            vote, metrics, guard = schedule.check_window(rounds)
            self.assertEqual(vote, expected)
            self.assertEqual(metrics, schedule.evaluate(rounds[:5])[1])
            self.assertEqual(guard["window_change_pct"], last["change_pct"])
        fewer = [invalid] * 9 + [fast] * 5
        self.assertEqual(schedule.window_audit(fewer, 25, True, 12)[0], [1] * 12 + [2] * 2)
        self.assertEqual(schedule.check_window(fewer)[0], "pass")
        self.assertEqual(schedule.check_window([invalid] * 25)[0], "control_drift")
        self.assertEqual(schedule.check_window([fast] * 6 + [slow] * 6)[0], "window_unstable_candidate")
        with self.assertRaises(ValueError):
            schedule.window_audit([fast] * 11, 25, True, 12)

    def test_wide_retry_spawns_fresh_processes_and_replays_surplus(self):
        for bad, widths in ((0, [12]), (7, [12]), (10, [12, 3])):
            sizes = []
            def capture(runner, libraries, *args):
                sizes.append(len(libraries) // 3)
                result = []
                for i, _ in enumerate(libraries):
                    x = 130 if len(sizes) == 1 and i % 3 == 2 and i // 3 < bad else 100
                    result.append((x, x, [(1, x, x)] * 21, []))
                return result
            with patch.object(schedule, "interleaved", capture):
                rounds, raw, _ = schedule.series("r", ("a", "b"), ("x",), "snapshot", "ordinary", "read",
                                                25, True, True, True, 21, True, 12)
            self.assertEqual(sizes, widths)
            schedule.replay(raw, rounds, 21)
            self.assertEqual(schedule.check_window(rounds)[0], "pass")
            self.assertEqual(len(raw), 63 * sum(widths))
            self.assertEqual(schedule.window_audit(rounds, 25, True, 12)[1]["windows"], len(widths))

    def test_noisy_series_never_votes(self):
        def round_for(a, b):
            return schedule.timing_round(((a, a), (b, b), (a, a)))
        good = round_for(100, 95)
        self.assertEqual(schedule.evaluate([round_for(100, 105)] * 5)[0], "pass")
        self.assertEqual(schedule.evaluate([round_for(100, 105.001)] * 5)[0], "slow")
        slow = round_for(100, 106)
        drift = schedule.timing_round(((100, 100), (100, 100), (110, 110)))
        gap = schedule.timing_round(((100, 100), (100, 90), (100, 100)))
        for r, reason in [(gap, "clock_gap"), (drift, "control_drift")]:
            self.assertEqual(schedule.evaluate([r] * 25), (reason, {}))
        for controls, reason in [(True, "unstable_controls"), (False, "unstable_candidate")]:
            group = [round_for(v if controls else 100, v) for v in (80, 90, 100, 110, 120)]
            self.assertEqual(schedule.evaluate(group)[0], reason)
        _, a = schedule.evaluate([good] * 5)
        decision, b = schedule.evaluate([slow] * 5)
        self.assertEqual(decision, "slow")
        self.assertEqual(schedule.verdict([]), "inconclusive")
        self.assertEqual(schedule.verdict([b]), "inconclusive")
        self.assertEqual(schedule.verdict([b, a]), "inconclusive")
        self.assertEqual(schedule.verdict([b, a, b]), "slowdown")
        self.assertEqual(schedule.verdict([b, a, a]), "pass")

    def test_every_round_rotates_in_complete_triplets(self):
        for width in range(1, schedule.REQUIRED + 1):
            n = 3 * width
            for batch in range(35):
                order = list(schedule.worker_order(n, batch))
                self.assertEqual(sorted(order), list(range(n)))
                self.assertEqual(order[0], batch % width * 3)
                self.assertEqual([j % 3 for j in order], [0, 1, 2] * width)
                for j in range(0, n, 3):
                    self.assertEqual(order[j:j+3], list(range(order[j], order[j]+3)))
        for n in (0, 2, 4):
            with self.assertRaises(ValueError):
                list(schedule.worker_order(n, 0))

    def test_interleaving_and_worker_teardown(self):
        calls = []
        jobs = []
        class Worker:
            def __init__(self, command, **options):
                self.index = len(jobs)
                self.finished = False
                self.stdin = io.StringIO()
                self.stdin.flush = lambda: calls.append(self.index)
                self.stdout = io.StringIO("ready\n" + "batch\tread\t2\t100\t99\n" * lengths[self.index])
                jobs.append(self)

            def poll(self):
                return 0 if self.finished else None

            def kill(self):
                self.finished = True

            def wait(self):
                self.finished = True
                return 0

        args = ("bench", ("base", "new", "base"), ("fixture", "path"), "snapshot", "ordinary", "read", False)
        for rotate in (False, True):
            jobs.clear()
            calls.clear()
            lengths = (7,) * 6
            with patch.object(schedule.subprocess, "Popen", Worker):
                results = schedule.interleaved(args[0], args[1] * 2, *args[2:], rotate=rotate)
            self.assertEqual(len(results), 6)
            expected = [0, 1, 2, 3, 4, 5]
            alternate = [3, 4, 5, 0, 1, 2] if rotate else expected
            self.assertEqual(calls, (expected + alternate) * 3 + expected)
        for lengths in [(7, 7, 7), (7, 2, 7), (7, 7, 8)]:
            jobs.clear()
            calls.clear()
            with patch.object(schedule.subprocess, "Popen", Worker):
                if lengths == (7, 7, 7):
                    self.assertEqual(len(schedule.interleaved(*args)), 3)
                    self.assertEqual(calls, [0, 1, 2] * 7)
                else:
                    with self.assertRaises(ValueError):
                        schedule.interleaved(*args)
                self.assertTrue(all(j.finished and j.stdin.closed and j.stdout.closed for j in jobs))

    def test_window_cpu_changes_use_matching_samples_and_all_triples(self):
        batches, rounds = [], []
        for i, factors in enumerate(((1, 2, 1), (2, 4, 2), (3, 5, 3)), 1):
            rates = ([100, 100, 100, 800, 140, 140, 140] if i < 3 else [100] * 7)
            for stage, factor in zip(schedule.STAGES, factors, strict=True):
                samples = [factor * rate for rate in rates]
                if i == 3 and stage == "after":
                    samples[-3:] = [250] * 3
                batches.extend((i, stage, n, i, 100, i * v) for n, v in enumerate(samples, 1))
            rounds.append(dict(accepted=int(i == 1)))
        first, second = schedule.batch_trends(batches, rounds, [1, 1, 2], 7)
        self.assertEqual((first["window"], first["rounds"], first["eligible"]), (1, 2, 1))
        self.assertEqual((first["control_early_ns"], first["candidate_late_ns"]), (150, 420))
        self.assertAlmostEqual(first["control_shift_pct"], 40)
        self.assertAlmostEqual(first["candidate_shift_pct"], 40)
        self.assertEqual((first["ratio_shift_pct"], first["ratio_mad_pct"]), (0, 0))
        self.assertEqual((second["window"], second["rounds"], second["eligible"]), (2, 1, 0))
        self.assertEqual(second["control_shift_pct"], 0)
        self.assertAlmostEqual(second["ratio_shift_pct"], -50)
        for bad in ([2, 2, 3], [1, 3, 3], [1, 2, 1], [1, 2]):
            with self.assertRaises(ValueError):
                list(schedule.batch_trends(batches, rounds, bad, 7))
        with self.assertRaises(ValueError):
            list(schedule.batch_trends(batches[:-1], rounds, [1, 1, 2], 7))

    def test_replay_checks_every_stage_and_its_median(self):
        batches = [(1, stage, n, 10, value, value) for stage, value in zip(schedule.STAGES, (100, 91, 100))
                   for n in range(1, 8)]
        r = schedule.timing_round([(10, 10), (9.1, 9.1), (10, 10)])
        schedule.replay(batches, [r])
        for invalid in [batches[1:], batches[::-1], [*batches, batches[0]]]:
            with self.assertRaises(ValueError):
                schedule.replay(invalid, [r])
        with self.assertRaises(ValueError):
            schedule.replay(batches, [dict(r, accepted=0)])

    def test_replay_distinguishes_batch_variation_from_process_medians(self):
        batches, rounds = [], []
        for i, cpu in enumerate([20, 90, 95, 100, 105, 110, 50, 60, 75], 1):
            # The first triplet fails the control check. Only the next five make up the primary vote.
            times = (cpu, 100, 50 if i == 1 else cpu)
            for stage, mid in zip(schedule.STAGES, times, strict=True):
                offsets = [-20] * 3 + [0] + [20] * 3 if stage == "after" else [0] * 7
                batches.extend((i, stage, j, i, mid * i, (mid + diff) * i) for j, diff in enumerate(offsets, 1))
            rounds.append(schedule.timing_round([(n, n) for n in times]))
        expected = dict(control_cpu_mad_pct=5.0, candidate_cpu_mad_pct=0.0, control_batch_cpu_mad_pct=0.0,
                        candidate_batch_cpu_mad_pct=20.0, control_batch_cpu_gap_pct=0.0,
                        candidate_batch_cpu_gap_pct=50.0)
        self.assertEqual(schedule.replay(batches, rounds), expected)
        self.assertEqual(schedule.replay(batches[:126], rounds[:6]), expected)
        self.assertEqual(schedule.replay(batches[:105], rounds[:5]), dict.fromkeys(expected, ""))
        with self.assertRaises(ValueError):
            schedule.replay([*batches[:-1], batches[0]], rounds)

    def test_rotation_pins_whole_series_and_preserves_noisy_limit(self):
        run = self.compare["compare_time"]
        rows = {"first": (("first",), (), ""), "second": (("second",), (), "")}
        assigned = []

        def capture(*args):
            samples = args[10]
            clocks = [(100, 100), (100, 100), (150, 150)]
            raw = [(i, s, j, 1, n, n) for i in range(1, 6)
                   for s, (n, _) in zip(schedule.STAGES, clocks, strict=True) for j in range(1, samples + 1)]
            return [schedule.timing_round(clocks)] * 5, raw, assigned[-1]

        args = argparse.Namespace(boundary="snapshot", storage="ordinary", jobs=1, rotation_cpus=[2, 5],
                                  attempts=5, interleave=True, batch_ms=1, spread_rounds=True,
                                  retry_window=0, rotate_rounds=True, retry_batches=21, confirm_noisy=False)
        ticks = iter([(4, 0, 0, 0, 0, 0, 0, 1), (10, 0, 0, 0, 0, 0, 0, 3)] * 6)
        with tempfile.TemporaryDirectory() as folder, \
                patch.dict(run.__globals__, series=capture, core_ticks=lambda cpu: next(ticks)), \
                patch("os.sched_getaffinity", side_effect=lambda _: {assigned[-1]} if assigned else {2, 5}), \
                patch("os.sched_setaffinity", side_effect=lambda _, cores: assigned.append(next(iter(cores)))):
            out = Path(folder)
            info = run(args, out, None, rows, {name: {"workload": "read"} for name in rows}, ("a", "b"))
            self.assertEqual(assigned, [2, 5, 2])
            self.assertEqual([r["status"] for r in info.values()], ["inconclusive"] * 2)
            self.assertEqual([r["cpu"] for r in corpus.read(out / "series.csv")], ["2", "2", "5", "5", "2", "2"])
            self.assertTrue(all((r["cpu_ticks"], r["steal_ticks"]) == ("8", "2")
                                for r in corpus.read(out / "series.csv")))

    def test_confirmation_retains_every_vote_and_requires_two_passing_cores(self):
        def step(state, decision, cpu):
            metrics = {"change_pct": 7 if decision == "slow" else 0}
            return state.add(decision, metrics, cpu)

        normal = schedule.SeriesVotes(False)
        for i in range(3):
            self.assertEqual(step(normal, "control_drift", i % 2), "inconclusive")
        self.assertFalse(normal.pending)
        with self.assertRaises(ValueError):
            step(normal, "pass", 1)

        enabled = schedule.SeriesVotes(True)
        self.assertEqual(step(enabled, "slow", 0), "inconclusive")
        for i in range(3):
            self.assertEqual(step(enabled, "clock_gap", i % 2), "inconclusive")
        self.assertTrue(enabled.pending)
        for decision, cpu in (("pass", 0), ("unstable_candidate", 1), ("pass", 0)):
            self.assertEqual(step(enabled, decision, cpu), "inconclusive")
        self.assertEqual(step(enabled, "pass", 1), "pass")
        self.assertEqual([v["change_pct"] for v in enabled.votes], [7, 0, 0, 0])
        self.assertEqual((enabled.noisy, enabled.extra), (4, 4))
        self.assertFalse(enabled.pending)

        for plan in (("slow", "slow"), ("slow", *["clock_gap"] * 3, "pass", "slow"),
                     (*["clock_gap"] * 3, "slow", "slow")):
            state = schedule.SeriesVotes(True)
            for i, decision in enumerate(plan):
                step(state, decision, i % 2)
            self.assertEqual(state.status, "slowdown")
            self.assertFalse(state.pending)

        state = schedule.SeriesVotes(True)
        for i in range(9):
            self.assertEqual(step(state, "unstable_controls", i % 2), "inconclusive")
        self.assertEqual(state.extra, 6)
        self.assertFalse(state.pending)

    def test_confirmation_replay_rejects_an_early_pass_and_incomplete_evidence(self):
        run = self.compare["compare_time"]
        name = "a"
        data = {name: ((name,), (), "")}
        assigned = []

        def capture(*args):
            trial = len(assigned)
            clocks = [100, 100, 120 if trial <= 3 else 100]
            raw = [(i, s, j, 1, n, n) for i in range(1, 6) for s, n in zip(schedule.STAGES, clocks, strict=True)
                   for j in range(1, args[10] + 1)]
            return [schedule.timing_round([(n, n) for n in clocks])] * 5, raw, assigned[-1]

        args = argparse.Namespace(boundary="snapshot", storage="ordinary", jobs=1, rotation_cpus=[2, 5],
                                  attempts=5, interleave=True, batch_ms=1, spread_rounds=True, retry_window=0,
                                  rotate_rounds=True, retry_batches=21, confirm_noisy=True)
        with tempfile.TemporaryDirectory() as folder, patch.dict(run.__globals__, series=capture), \
                patch("os.sched_getaffinity", side_effect=lambda _: {assigned[-1]} if assigned else {2, 5}), \
                patch("os.sched_setaffinity", side_effect=lambda _, cores: assigned.append(next(iter(cores)))):
            out = Path(folder)
            run(args, out, None, data, {name: {"workload": "read"}}, ("a", "b"))
            self.assertEqual(assigned, [2, 5, 2, 5, 2])
            summary, = corpus.read(out / "comparison.csv")
            self.assertEqual((summary["status"], summary["accepted"]), ("pass", "10"))
            rows = corpus.read(out / "series.csv")
            self.assertEqual([r["confirmation"] for r in rows], ["0", "0", "0", "1", "2"])
            self.assertEqual([r["verdict_after_series"] for r in rows], ["inconclusive"] * 4 + ["pass"])
            ranges = self.compare["series_ranges"]
            self.assertEqual(ranges(name, rows, summary, True)[0]["estimates"], 2)
            for bad in ([*rows[:-1], dict(rows[-1], cpu="5")], [*rows[:-1], dict(rows[-1], confirmation="3")],
                        [*rows[:3], dict(rows[3], verdict_after_series="pass")], rows[:-1]):
                with self.assertRaises(ValueError):
                    ranges(name, bad, summary, True)
            with self.assertRaises(ValueError):
                ranges(name, rows, summary, False)

    def test_driver_retries_and_votes_without_manual_decisions(self):
        run = self.compare["compare_time"]
        rows = {name: ((name,), (), "") for name in ("ok", "slow", "noisy", "single", "marginal")}
        plans = {"ok": [100], "slow": [107, 108], "noisy": [None] * 3, "single": [106, 98, 99],
                 "marginal": [None, 106, 105, 107]}
        calls = {name: [] for name in rows}

        def capture(runner, libs, entry, boundary, storage, workload, attempts, longer, interleave, spread,
                    batch_count, rotate, first_width):
            self.assertTrue(interleave and spread and rotate)
            name, = entry
            value = plans[name][len(calls[name])]
            calls[name].append(longer)
            clocks = [100, 100 if value is None else value, 120 if value is None else 100]
            measurements = [(n, n) for n in clocks]
            raw = [(i, s, j, 2, n * 2, n * 2) for i in range(1, 6)
                   for s, n in zip(schedule.STAGES, clocks, strict=True) for j in range(1, batch_count + 1)]
            return [schedule.timing_round(measurements)] * 5, raw, 0

        args = argparse.Namespace(baseline="a", candidate="b", boundary="snapshot", storage="packed",
                                  jobs=2, rotation_cpus=[], attempts=5, interleave=True, batch_ms=2, spread_rounds=True,
                                  retry_window=0, rotate_rounds=True, retry_batches=21, confirm_noisy=False)
        with tempfile.TemporaryDirectory() as folder, patch.dict(run.__globals__, series=capture):
            out = Path(folder)
            info = run(args, out, None, rows, {name: {"workload": "read"} for name in rows}, ("a", "b"))
            self.assertEqual({name: row["status"] for name, row in info.items()},
                             dict(ok="pass", slow="slowdown", noisy="inconclusive",
                                  single="pass", marginal="slowdown"))
            self.assertEqual(calls["noisy"], [False, True, True])
            self.assertEqual(calls["marginal"], [False, True, True, True])
            self.assertEqual(calls["single"], [False, False, False])
            audit = corpus.read(out / "series.csv")
            self.assertTrue(all(set(corpus.CPU_COLUMNS) <= r.keys() for r in audit))
            self.assertTrue(all(r["control_batch_cpu_mad_pct"] == ("" if r["eligible"] == "0" else "0.0")
                                for r in audit))
            self.assertTrue(all(r["windows"] == "1" for r in audit))
            self.assertTrue(all(r["window"] == "1" for r in corpus.read(out / "paired.csv")))
            trends = corpus.read(out / "batch-windows.csv")
            self.assertEqual([(r["fixture"], r["series"], r["eligible"]) for r in trends],
                             [(r["fixture"], r["series"], r["eligible"]) for r in audit])
            self.assertTrue(all(float(r["ratio_shift_pct"]) == 0 for r in trends))
            self.assertEqual([r["target_ms"] for r in audit if r["fixture"] == "noisy"], ["2", "6", "6"])
            self.assertEqual([r["batches"] for r in audit if r["fixture"] == "noisy"], ["7", "21", "21"])
            self.assertEqual([r["batches"] for r in audit if r["fixture"] == "slow"], ["7", "7"])
            self.assertEqual(len(corpus.read(out / "batches.csv")), sum(int(r["batches"]) for r in audit) * 5 * 3)
            self.assertEqual(len(corpus.read(out / "comparison.csv")), len(rows))

    def test_longer_series_requires_and_replays_every_batch(self):
        for size in corpus.RETRY_BATCHES:
            data = [["batch", "read", "2", "100", "99"]] * size
            self.assertEqual(corpus.batch_result(data, "a", "read", False, size)[:2], (50, 49.5))
            samples = [(1, stage, n, 2, 100, 99) for stage in schedule.STAGES for n in range(1, size + 1)]
            expected = schedule.timing_round([(50, 49.5)] * 3)
            schedule.replay(samples, [expected], size)
            for wrong in (size - 1, size + 1, *set(corpus.RETRY_BATCHES) - {size}):
                with self.assertRaises(ValueError):
                    corpus.batch_result(data, "a", "read", False, wrong)
                with self.assertRaises(ValueError):
                    schedule.replay(samples, [expected], wrong)

    def test_spread_uses_independent_workers_for_every_collected_round(self):
        widths = []
        def processes(runner, libraries, *args):
            self.assertEqual(libraries, ("a", "b", "a") * (len(libraries) // 3))
            widths.append(len(libraries) // 3)
            data = []
            for i, _ in enumerate(libraries):
                value = 125 if len(widths) == 1 and i in (2, 8) else 100
                data.append((value, value, [(1, value, value)] * 7, []))
            return data
        for limit, expected in ((25, [5, 2]), (6, [5, 1])):
            widths.clear()
            with patch.object(schedule, "interleaved", processes):
                rounds, raw, _ = schedule.series("r", ("a", "b"), ("x",), "snapshot", "ordinary",
                                                "read", limit, False, spread=True)
            self.assertEqual(widths, expected)
            self.assertEqual(len(rounds), sum(widths))
            schedule.replay(raw, rounds)
            self.assertEqual(schedule.evaluate(rounds)[0], "pass" if limit == 25 else "control_drift")

    def test_overlapping_groups_and_whole_corpus_regressions(self):
        decide = self.compare["decide"]
        speed = {"target": {"change_pct": -10}, "target_2": {"change_pct": 1}}
        self.assertEqual(decide(speed, speed, {}, {}), "no_speedup")
        speed["target_2"]["change_pct"] = -1
        self.assertEqual(decide(speed, speed, {}, {}), "pass")
        for reason in ("slowdown", "inconclusive"):
            self.assertEqual(decide(speed, speed, {"other": reason}, {}), reason)
        self.assertEqual(decide(speed, speed, {}, {"other": ["peak"]}), "memory_growth")
        with tempfile.TemporaryDirectory() as folder:
            a, b = Path(folder) / "a", Path(folder) / "b"
            a.write_text("a\nb\n")
            b.write_text("b\nc\n")
            available = dict.fromkeys("abcd")
            groups = self.compare["targets"]([a, b], available)
            self.assertEqual(groups, {"target": {"a", "b"}, "target_2": {"b", "c"}})
            for invalid in ("", "b\nb", "unknown"):
                b.write_text(invalid)
                with self.assertRaises(ValueError):
                    self.compare["targets"]([a, b], available)

    def test_storage_speed_targets_keep_all_measures_and_global_checks(self):
        select = self.compare["speed_targets"]
        decide = self.compare["decide"]
        with tempfile.TemporaryDirectory() as folder:
            a, b, c = (Path(folder) / name for name in "abc")
            for path in (a, b, c):
                path.write_text(path.name + "\n")
            available = dict.fromkeys("abcd")
            options = dict(require_faster_on=[a], require_ordinary_faster_on=[b], require_packed_faster_on=[c, b],
                           require_faster=True)
            groups = {"target": {"a"}, "ordinary_target": {"b"}, "packed_target": {"c"},
                      "packed_target_2": {"b"}, "all": set(available)}
            paths = {"target": a, "ordinary_target": b, "packed_target": c, "packed_target_2": b}
            for mode in ("ordinary", "packed"):
                args = argparse.Namespace(storage=mode, **options)
                selections, files, required = select(args, available)
                self.assertEqual((selections, files), (groups, paths))
                necessary = {"target", "all", mode + "_target"}
                if mode == "packed":
                    necessary.add("packed_target_2")
                self.assertEqual(set(required), necessary)
                for label in groups:
                    speed = {k: {"change_pct": 0 if k == label else -1} for k in groups}
                    self.assertEqual(decide(speed, required, {}, {}), "no_speedup" if label in necessary else "pass")
                for status in ("slowdown", "inconclusive"):
                    self.assertEqual(decide(speed, required, {"d": status}, {}), status)
                self.assertEqual(decide(speed, required, {}, {"d": ["peak"]}), "memory_growth")
                args.require_faster_on = [a, b]
                later, more, extra = select(args, available)
                self.assertEqual(later, {**groups, "target_2": {"b"}})
                self.assertEqual(more, {**paths, "target_2": b})
                self.assertEqual(set(extra), necessary | {"target_2"})
            c.write_text("missing\n")
            with self.assertRaises(ValueError):
                select(argparse.Namespace(storage="ordinary", **options), available)

    def test_storage_speed_targets_cannot_be_ignored(self):
        main = self.compare["main"]
        prefix = ["compare-native.py", "a", "b", "input", "out"]
        for mode, other in (("ordinary", "packed"), ("packed", "ordinary")):
            flag = "--require-" + mode + "-faster-on"
            for options in (["--storage", other], ["--memory-only"]):
                with patch.object(sys, "argv", [*prefix, flag, "group", *options]), \
                        patch("sys.stderr", io.StringIO()), self.assertRaises(SystemExit) as exc:
                    main()
                self.assertEqual(exc.exception.code, 2)
            with patch.object(sys, "argv", [*prefix, flag, "group"]), \
                    patch.dict(main.__globals__, run_report=lambda args: {"status": "pass"}):
                self.assertEqual(main(), 0)

    def test_manifest_report_keeps_missing_files_retries_and_independent_failures(self):
        report = self.compare["manifest_report"]
        with tempfile.TemporaryDirectory() as folder:
            out = Path(folder)
            corpus.save(out / "manifest-coverage.csv", "fixture status",
                        [("a", "matched"), ("b", "unselected"), ("c", "matched")])
            memory = [("a", "dash", "", 4, 4, 2, 2, 10, 11), ("c", "hls", "workspace", 5, 5, 2, 3, 10, 10)]
            columns = "fixture workload growth baseline_peak candidate_peak baseline_workspace candidate_workspace baseline_rss candidate_rss"
            corpus.save(out / "memory.csv", columns, memory)
            report(out, "ordinary", {"a", "c"}, True)
            a, b, c = corpus.read(out / "manifests.csv")
            self.assertEqual((a["status"], b["status"], c["status"]), ("pass", "unselected", "memory_growth"))
            self.assertEqual((a["timing"], a["baseline_ns"], a["retries"]), ("not_measured", "", ""))
            self.assertEqual((a["candidate_rss"], b["candidate_peak"], c["growth"]), ("11", "", "workspace"))
            corpus.save(out / "comparison.csv",
                        "fixture status control_ns candidate_ns change_pct control_cpu_ns candidate_cpu_ns cpu_change_pct",
                        [("c", "inconclusive", "", "", "", "", "", ""), ("a", "pass", 100, 91, -9, 99, 99, 0)])
            corpus.save(out / "series.csv", "fixture series decision verdict_after_series control_ns candidate_ns "
                        "change_pct control_cpu_ns candidate_cpu_ns cpu_change_pct",
                        [("a", 1, "control_drift", "inconclusive", *[""] * 6),
                         ("c", 1, "clock_gap", "inconclusive", *[""] * 6),
                         ("a", 2, "pass", "pass", 100, 91, -9, 99, 99, 0)])
            report(out, "packed", {"a", "c"}, False)
            a, b, c = corpus.read(out / "manifests.csv")
            self.assertEqual((a["storage"], a["retries"], a["noisy_series"]), ("packed", "1", "1"))
            self.assertEqual((a["voting_series"], a["baseline_shift"], c["voting_series"]), ("1", "", "0"))
            self.assertEqual([(r["scope"], r["estimates"], r["control_span_pct"])
                              for r in corpus.read(out / "series-ranges.csv")],
                             [("voting", "1", ""), ("estimated", "1", "")])
            self.assertEqual((a["candidate_ns"], a["baseline_cpu_ns"], a["change_pct"]), ("91", "99", "-9"))
            self.assertEqual((c["status"], c["timing"], c["candidate_ns"]), ("memory_growth", "inconclusive", ""))
            for broken in (memory[:1], memory + memory[:1]):
                corpus.save(out / "memory.csv", columns, broken)
                with self.assertRaises(ValueError):
                    report(out, "ordinary", {"a", "c"}, True)

    def test_series_ranges_distinguish_retries_from_voting_series(self):
        ranges = self.compare["series_ranges"]
        def point(wall, cpu, change, decision, status="inconclusive"):
            return dict(control_ns=str(wall), candidate_ns=str(wall + 5), change_pct=str(change),
                        control_cpu_ns=str(cpu), candidate_cpu_ns=str(cpu + 5), cpu_change_pct=str(change),
                        decision=decision, verdict_after_series=status)

        rows = [point(100, 98, 6, "slow"), point(300, 290, 0, "unstable_controls"),
                point(102, 102, 3, "pass"), point(101, 100, 4, "pass", "pass")]
        summary = rows[-1]
        votes, all_points = ranges("a", rows, summary)
        self.assertEqual((votes["estimates"], all_points["estimates"]), (3, 4))
        self.assertEqual((votes["control_max_ns"], all_points["control_max_ns"]), (102, 300))
        self.assertLess(votes["control_span_pct"], 3)
        self.assertEqual((votes["control_cpu_span_pct"], votes["control_shift"]), (4, 1))
        self.assertEqual(all_points["control_span_pct"], 100)
        for field in ("control_ns", "candidate_ns", "change_pct", "control_cpu_ns", "candidate_cpu_ns", "cpu_change_pct"):
            with self.subTest(field=field), self.assertRaises(ValueError):
                ranges("a", rows, dict(summary, **{field: "99"}))
        for bad in (dict(control_ns="0"), dict(control_ns="nan"), dict(candidate_cpu_ns="inf"),
                    dict(decision="pass"), dict(verdict_after_series="pass")):
            with self.assertRaises(ValueError):
                ranges("a", [dict(rows[0], **bad), *rows[1:]], summary)

    def test_single_byte_increase_outside_the_target_fails(self):
        with tempfile.TemporaryDirectory() as folder:
            row = dict.fromkeys(corpus.MEMORY, 4)
            base = {"a": row, "b": row}
            new = {"a": dict(row, rss=200), "b": dict(row, workspace_peak=5)}
            verify = {key: dict(peak_tracked_heap_bytes=42, peak_source_buffer_bytes=10,
                                peak_other_tracked_heap_bytes=32) for key in base}
            self.assertEqual(self.compare["compare_memory"](Path(folder), base, base, new, [verify, verify]),
                             {"b": ["workspace_peak"]})


if __name__ == "__main__":
    unittest.main()
