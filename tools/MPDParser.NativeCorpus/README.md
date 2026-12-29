# Native manifest corpus

The C23 runner checks UTF-8 input against a native parser library. It covers tracked MPD and M3U8 fixtures, generated 32,768-row timelines and ranged playlists, a 4 MiB XML comment, Unicode, BOM, malformed input, and guarded buffer tails.

The corpus checks resolved DASH plans, compact and recipe parity, streamed HLS master tracks, and parity between compact and packed HLS media using the measured run capacities. It also checks DASH snapshot refreshes and live windows, HLS delta updates with retained keys and parts, date-range changes, and variable expansion.

Every manifest has a content fingerprint in [expected-content.csv](expected-content.csv) or [expected-historical-content.csv](expected-historical-content.csv). The fingerprint follows the public data in output order, including track metadata, resolved URLs, segment times, ranges, and HLS keys and declarations. The first reference was captured from the verified native corpus at commit `87792a9`. Additions are checked against an earlier native build and the current build. The standalone DASH and HLS checks also verify hand-derived values from their manifests. Review affected results before updating fingerprints for an intentional change.

~~~powershell
./Invoke-Utf8Corpus.ps1 -LlvmBin $llvm -WorkDirectory "$work/corpus" -Candidate "$work/native/mpdparser_c.dll"
./Invoke-StandaloneChecks.ps1 -LlvmBin $llvm -BuildDirectory "$work/native" -WorkDirectory "$work/checks"
~~~

Running `Invoke-Utf8Corpus.ps1` prepares the full historical DASH and HLS corpus and verifies the content fingerprints. It uses Python 3 and downloads the pinned examples during preparation. Pass `-Python` to select a Python executable or `-Quick` to verify only checked-in and built-in synthetic fixtures. Native CI runs the same command and compares all four platform reports.

On Linux and macOS, build both CMake targets `mpdparser_c` and `mpdparser_c_test`. Set `$library` to the built `libmpdparser_c.so` or `libmpdparser_c.dylib` and `$clang` to the same Clang executable used to build the library.

~~~powershell
./Invoke-Utf8Corpus.ps1 -Compiler $clang -WorkDirectory "$work/corpus" -Candidate $library
./Invoke-StandaloneChecks.ps1 -Compiler $clang -BuildDirectory $build -WorkDirectory "$work/checks"
~~~

The standalone `*-check.c` sources exercise individual API contracts. Checks declared with `test_main` load the shared library. Other checks link the Windows build objects or the CMake test archive, which also provides the private functions used by the internal HLS expansion check.

Pass `-MemoryCsv` and `-ProcessMemoryCsv` to collect memory measurements alongside `corpus-native.csv`. The per-fixture report counts live requested payload bytes for the input buffer and corpus workspaces, including buffers used to compare parser paths. The source and remaining heap peaks may occur at different points. The process report covers peak resident memory for the entire corpus runner, including the loaded library, allocator, and stack. On Linux it reads `VmHWM` from `/proc/self/status` to measure the current address space.

GitHub Actions compares corpus rows on Windows and Linux on x64 and ARM64 and publishes the matching results and memory measurements in the `manifest-report` artifact. The summary records separate DASH and HLS counts. The corpus includes the historical 108-case and 111-case DASH comparisons, the DASH manifest matrix, the 33-case HLS suite, and older HLS benchmark and API contract inputs. The dense DASH URL fixture uses synthetic hostnames and parameters while preserving URL lengths, track order and timing.

The [DASH catalog](historical-dash.csv) and [HLS catalog](historical-hls.csv) record the source, size and SHA-256 of each historical input. The materializer reads fixtures from the DASH and HLS archives and generates the larger synthetic playlists, including HLS media and part workloads with 32,768 rows. It fetches the pinned MPEG examples, the Apple playlists and the published LL-HLS and RFC 8216 examples. All inputs must match their recorded bytes before parsing. A delta playlist's `previous` entry names its full playlist. The runner parses that playlist and checks the delta's restored history and new rows as one snapshot. The parser resolves referenced URLs without fetching media. [MPEG examples](https://github.com/MPEGGroup/DASHSchema/tree/cc941bd4e2e4fb3ea6c7b1c37d3d5edf2ef3fbfe) · [DASH-IF LiveSim2](https://github.com/Dash-Industry-Forum/livesim2) · [Apple HLS examples](https://developer.apple.com/streaming/examples/) · [RFC 8216](https://www.rfc-editor.org/rfc/rfc8216.html#section-8).

~~~powershell
python ./materialize_historical_corpus.py --output "$work/historical"
./Invoke-Utf8Corpus.ps1 -Compiler $clang -WorkDirectory "$work/corpus" -Candidate $library -HistoricalFixtures "$work/historical/additional.tsv"
~~~

For an offline run, supply `--mpeg-source` with the pinned MPEG example files and `--hls-source` with the archived official HLS playlists. Both directories use the original filenames and the same SHA-256 checks.

If you have the text of RFC 8216, pass `--rfc-source /path/to/rfc8216.txt` to extract sections 8.1 through 8.7 locally. This option and `--hls-source` are mutually exclusive. The materializer still downloads the Apple examples. With `--allow-unavailable-hls` a failed Apple download leaves the RFC examples available. A missing file, malformed section or mismatched playlist hash fails the run.

The historical catalogs include original LF versions of fixtures also checked in with CRLF. For HLS delta cases, the runner uses a bounded file window to prepare the previous snapshot when the source API supports it. The window is released before the update is parsed.

The Windows and Linux x64 jobs also check the emitted Release code for `find_pair`. The check rejects a per-candidate scalar bit scan inside the SIMD loop and an extra remaining-byte counter updated on each block. It follows control flow in the object, so ordinary register allocation and block layout changes can pass. Run `python ../check-native-disassembly.py --objdump <llvm-objdump> <dash-xml Release object>` to check a local x64 build.

Run the Native CI workflow with `measure_performance` to measure every manifest on the four GitHub-hosted runners. A stable `release_version` also enables measurement. The timing pass measures repeated native snapshot reads with the input and buffers already in memory. For a delta playlist it times the update with the previous snapshot already parsed. Its report lists the input buffer and active heap workspace separately. The verification pass records the peak heap while comparing multiple parser paths and can retain several outputs at once. The `manifest-report` artifact includes the four-platform CSV and the Linux x64 table used in the release notes.

## Parallel parsing on Linux

From the repository root, pass the fixture list generated by `Invoke-Utf8Corpus.ps1` and a new output directory.

```sh
python3 -B tools/native_batch.py .artifacts/native/libmpdparser_c.so \
  .artifacts/corpus/fixtures.tsv .artifacts/batch --workers 4
```

The command checks direct reads and batches with one and four workers in each storage mode. Set `--workers` to change the parallel limit. It compares document order, per-input fingerprints, all expanded HLS URL bytes and retained buffer sizes. A mismatch fails the run. The default requires every registered input. For a local subset, `--allow-partial` records omissions in `manifest-coverage.csv`. Use `--check-only` for the correctness checks alone.

The benchmark submits the entire list as one batch of prepared inputs. Timings include starting and joining workers. File I/O, workspace sizing, history preparation and result verification are outside the timer. Each round starts three processes with independent buffers. The runner alternates individual calls in the order direct, parallel, direct. It pins the two direct processes to the same CPU. The batch process can use the full allowed CPU set. Sample zero records the first call. The median of seven subsequent calls supplies each time.

Process CPU time sums work across threads. Each RSS peak covers one process through its last read and includes the entire input set, workspaces, driver and threads. It excludes the other two processes waiting to take their turns. In CSV reports, zero requested workers denotes direct reads.

The comparison rejects rounds with more than 3% drift between direct controls or a clock gap over 3% within either control. It takes up to 12 rounds to obtain five valid ones. Fewer than five or a median absolute deviation above 3% of the median speedup gives an inconclusive timing. `result.json` reports batch throughput separately from the per-manifest measurements in `compare-native.py`.

## Linux profiling and automatic comparison

The manual `measure_performance` workflow also compares the current revision with its first parent on Linux x64. Download `native-profile` for the CSV files and JSON decisions. For a local run use Clang and LLVM 22, CMake, PowerShell and Python 3.11 or newer. Build both libraries with the same Release configuration. Run these commands from the repository root with absolute paths in `base`, `candidate` and `work`. Use a fresh output directory for each report.

~~~bash
python3 -B tools/test_profile_native.py
pwsh -NoProfile -File tools/MPDParser.NativeCorpus/Invoke-Utf8Corpus.ps1 \
  -Compiler clang-22 -WorkDirectory "$work/corpus" -Candidate "$candidate"
fixtures="$work/corpus/fixtures.tsv"
python3 -B tools/profile-native.py "$candidate" "$fixtures" "$work/profile" --rotate-cpus --jobs 2
python3 -B tools/compare-native.py "$base" "$candidate" "$fixtures" "$work/comparison" \
  --storage both --rotate-rounds --retry-window 12 --batch-ms 1 --retry-batches 21 --jobs 1
python3 -B tools/native_layout.py "$base" "$candidate" "$work/profile" "$work/comparison" "$work/layout"
~~~

On Linux, `--rotate-cpus` pins the timer and sampler to one CPU for a profiling pass. A retry uses the next allowed CPU. Check `clock-checks.csv` for each decision. On x86-64, use `parser-callers.csv` to see which direct calls the profiler could verify and which paths from the counting run match those calls. For ambiguous paths, check `source_matches` and `evidence_ids`. For unverified return addresses, see `parser-returns.csv`. Join its `other_entry` rows to `parser-jumps.csv` by `record` to inspect possible tail calls and the available stack and path evidence. When the worker is pinned to one CPU, `cpu_ticks` and `steal_ticks` in the clock and series reports show total Linux CPU ticks and the portion attributed to hypervisor wait. These coarse counters do not affect timing decisions.

The profiler and comparison require all registered manifests by default. To diagnose a local download failure, use the commands below to prepare a partial list. Add `--allow-partial` explicitly to the Python profiling and comparison commands. Check `unavailable.csv` for transport failures and `manifest-coverage.csv` for each included or missing input. The materializer still rejects incorrect hashes and missing local files. A partial result covers only the listed files.

~~~bash
python3 -B tools/MPDParser.NativeCorpus/materialize_historical_corpus.py \
  --output "$work/history" --allow-unavailable-hls
pwsh -NoProfile -File tools/MPDParser.NativeCorpus/Invoke-Utf8Corpus.ps1 \
  -Quick -Compiler clang-22 -WorkDirectory "$work/quick" -Candidate "$candidate"
cat "$work/quick/fixtures.tsv" "$work/history/additional.tsv" > "$work/available.tsv"
fixtures="$work/available.tsv"
~~~

The comparison verifies the fingerprints, complete result rows and length-prefixed HLS URL bytes before timing. Each manifest runs in a separate process for peak and retained heap measurements. Growth in tracked source, workspace or peak bytes fails the check. Process RSS and allocation counts are diagnostic. Use `--memory-only` for this verification alone.

Both tools load verified copies of the Release libraries from the report directory. Preserve the directory to reproduce a run. The profile uses separate executables for timing, CPU sampling and counting. See `observations.csv` for sampled addresses, `driver-calls.csv` for allocation and file calls, and `work.csv` for operation counts and call paths. The detailed validation, history and transfer reports use the same manifest, storage mode and phase. The `url-cache.csv` report shows HLS cache probes, hits and the first difference in each unequal pair.

Use `byte-equality.csv` to find long SSE2 comparisons that stop in the first 16 bytes. Group by `path` to distinguish URL cache lookups from other callers. Counts of bytes describe one operand. Overlapping tail loads are included in `loaded_bytes` and reported separately in `overlap_bytes`.

For a full memory profile, filter `heap-sites.csv` by fixture and storage mode and sort by `peak_bytes`. The table identifies the active allocations at the first combined peak. Compare with `retained_bytes` to see which buffers remained when parsing finished. Follow individual block numbers through `heap-events.csv` and resolve the driver calls in `heap-frames.csv`. A separate executable traces these requests and checks its totals against the isolated memory run.

Use `hls-storage.csv` to compare HLS media workspace capacity with the completed result. See `hls-buffers.csv` for the individual arrays. Match their block numbers to `heap-events.csv` within the same fixture and storage mode. For a delta playlist the seed and update have distinct snapshot numbers. A slot left empty at the end may have been used during parsing.

Use `hls-url-storage.csv` to separate packed URL headers, indexes, encoded tokens and raw row data. Match the fixture, storage and snapshot to `hls-storage.csv`. The segment and part totals are already included in the text buffer. Profiles check stored token bytes against the counting build.

On Linux x86-64, use `hls-url-costs.csv` to separate URL prefix and suffix comparisons, numeric rules, digit reads and token checks. The `caller` column identifies which operation requested a prefix comparison. Look up the sample IDs in `owners.csv`.

Use `hls-run-sizing.csv` to see which HLS segments continue a fixed-duration run and which require handling ranges, duration changes or metadata. On Linux x86-64, `hls-run-costs.csv` separates samples in row preparation and run calculation. Blank estimates mean no samples were attributed to that stage.

Use `hls-live-rows.csv` to separate segments and parts by event reader, URL representation, range and storage layout. For numeric URLs, `recipe` counts rows that can defer rendering. An implicit range forces a comparison and enters `numeric_url`.

Use `hls-durations.csv` to see which EXTINF values require comma searches, decimal fields or the general number parser. Group by `path` to distinguish repeated sizing passes. The summary streams `work.csv` and collects all HLS call counts from a single pass over `calls.csv`.

On Linux x86-64, use `hls-event-costs.csv` to compare line iteration, delimiter search, trimming, tag lookup and event construction across readers. Each row has separate counts for tags and URI references. Follow `records` into `owners.csv` for the sampled call paths. Leave rows with missing time estimates or counts visible when reviewing coverage.

Use `hls-media-costs.csv` for the subsequent sizing and playback of media events. Compare time spent on segments, parts, runs, URL handling and row storage at a single boundary. If `paths` exceeds one, inspect `hls-media-paths.csv` for the count and URI bytes on each path. Match by fixture, storage mode, phase and reader. Time estimates cover the whole group.

Use `hls-lines.csv` to count ordinary lines, CR removal and full UTF-8 trims before classifying tags. A row represents a reader in one phase, so the same source line can contribute to sizing and parsing. The byte totals account for empty and discarded bodies. A blank LF count identifies a line supplied directly by the caller.

Use `hls-url-tokens.csv` to see which manifests validate or store hexadecimal and Base64URL tokens. Each row gives the parser phase, caller, total input, rejected tokens and bytes written for successful tokens. The counting build checks this report independently of the timed library.

Use `xml-entity-spans.csv` to separate literal bytes from XML references in validation and decoding. The report checks both byte totals against the consumed input recorded in `xml-values.csv`.

Use `delimiter-blocks.csv` to see how often a delimiter search needs zero, one, two, three, four or more vector loads. Compare `longer_loads` with `vector_loads` to find callers where searches of at least five blocks account for most reads. The test driver records its own HLS variable scan under `hls-variable-scan`.

On Linux x86-64, select one boundary in `delimiter-costs.csv` to compare sampled search time and load counts per caller. A blank time means that the group received no samples. A blank search count means the profile could not match the caller or its counts. Follow `records` back to `owners.csv` for the individual instructions.

On Linux x86-64, use `xml-scan-costs.csv` to compare time spent on character validation, names, attributes, text and other XML scanning stages. Select a single measurement boundary. Compare `calls` with `validations` to see how often a scan reuses previous validation. The `records` column links to sampled paths in `owners.csv`. A blank time indicates a stage with no samples.

For the next DASH stage, use `xml-resolution-costs.csv` to compare qualified names, namespace handling, nesting and searches for references. The `checked` column counts values sent for validation. Filter `xml-value-costs.csv` by the same manifest, storage mode, boundary and phase to inspect scalar reads and reference decoding across all calls to the validator. Use `records` to trace the samples to their owners.

Use `xml-vector-blocks.csv` to separate XML blocks that pass immediately, blocks accepted after filtering tabs and line breaks, and blocks requiring scalar decoding. The `leading_high` count identifies blocks that start with a non-ASCII byte. Link each row to `utf8-validation.csv` by fixture, storage, phase, owner, function and caller.

Use `xml-assignments.csv` to see how often the scanner encounters one-byte names, whitespace around `=` and malformed assignments. Completed prefixes are matched to the opening quotes counted in `xml-attributes.csv`. The two tables measure separate parts of the same attributes.

The `hls-variable-storage.csv` report checks the two spans copied around a variable token. Its direct Base64URL writes already appear in `hls-url-tokens.csv`. Use `base64url-blocks.csv` to see which manifests actually use the 32-, 16- and four-character decoding paths.

On Linux x64, pass the original CMake library paths to `native_layout.py` so it can check both object directories. It can use a profile of either library. It reads completed timings, including rejected comparisons, and writes [code layout diagnostics](../../docs/native-optimization.md#comparing-code-layout) without repeating the benchmarks. Use `layout.csv` to identify samples in changed object files and `layout-code.csv` to inspect changes to the individual functions. Both report the same samples.

When developing a series of optimizations, keep the first Release library in `original` and the most recently accepted library in `base`. Include the original library in every comparison after the first change. This catches small regressions that accumulate across several steps. In the manual workflow enable `measure_performance` and supply the full SHA of the starting commit in `reference_commit`.

~~~bash
python3 -B tools/compare-native.py "$base" "$candidate" "$fixtures" "$work/changes" \
  --reference "$original" --storage both --rotate-rounds --retry-window 12 --batch-ms 1 --retry-batches 21 --jobs 1
~~~

The top-level decision requires both `changes/step` and `changes/reference` to pass. Use these directories separately with `native_layout.py` and the corresponding library pair. A `--require-faster-on` list applies to both comparisons. Use `--reference-faster-on` to preserve an earlier group's improvement relative to the starting revision. The two comparisons verify identical candidate bytes, input contents, runner, URL results and timing settings.

Use `changes/candidate-repeats.csv` to check the same candidate across the two runs. The checker requires matching workloads and tracked memory. It lists RSS and reports any shift over 3% in either clock separately from the timing decisions for each baseline. The `step_cpus` and `reference_cpus` columns identify the cores that supplied votes. Compare `placement` with the two span columns to check for variation on the same core. The report retains the counts of rejected series separately.

Start with `owner-totals.csv` to see which functions and operations account for the most time. In `owners.csv`, each record links the evidence for that assignment back to one data row in `addresses.csv`. The report preserves unassigned samples and checks counts separately for each manifest, mode and measurement boundary.

On Linux x86-64 with work counters, use `owner-units.csv` to distinguish local functions with the same name. Select one storage mode and measurement boundary, then sort by `estimated_ns` for total cost or `gap_ns` for time without a matching work counter. Follow `records` into `owners.csv` and `cost-gaps.csv` to inspect the corresponding instructions and possible call paths.

Use `owner-breakdown.csv` to see how much of a measurement belongs to the parser and the driver. For example, `hls-variable-scans.csv` reports the driver's search for variable definitions and references before selecting a media API. It includes the number of candidate markers, the bytes searched and the estimated time for each scan.

For HLS updates on Linux x86-64, `history-callbacks.csv` shows how much of the previous playlist each preparation and read API requested through a seekable source. Use `history-sites.csv` to trace a sample back to the API, the parser call site and the operation in the driver. A row with reads and zero samples means the sampler missed those reads.

Use the comparison's `identical-inputs.csv` to check repeated inputs under different fixture names. The format, file contents and history must match for the rows to share an anchor. The checker requires consistent tracked memory and expected results, flags timing differences and keeps each fixture's verdict. The [optimization guide](../../docs/native-optimization.md#comparing-repeated-series) explains the spans and status values.

Check `prepared-coverage.csv` for the work done during one parse with prepared buffers. The profiler requires every call, operation and byte count to match the corresponding parse in the full snapshot, including the chain of call sites. On Linux x86-64, `prepared-owner-paths.csv` and `owner-paths.csv` link the two sets of samples to `calls.csv`. Each table reports its own sample totals. Keep the two boundaries separate when summing time.

On a shared Linux host, test the schedule with two copies of the same library first. `--spread-rounds` alternates batches across independent A/B/A rounds. `--rotate-rounds` also varies which round goes first for each batch, keeping the three stages together. Use `--jobs 1` to keep all measurements on one core. `--retry-batches 21` takes three times as many samples per stage after a noisy series.

To move retries between cores, use `--jobs 1 --rotate-cpus` in a timed comparison. The first pass uses the first allowed CPU. Each retry pass uses the next one, cycling through the list in `result.json` under `rotation_cpus`. The two controls and the candidate stay together on the CPU recorded in `series.csv`. Restrict the allowed CPUs with `taskset` if needed.

For interleaved runs, use `batch-windows.csv` to see whether control and candidate CPU times moved together during a window. The signed shifts compare early and late batches. The ratio uses matching batch positions. These diagnostics include rejected triplets, even in a window with no eligible measurements.

For unstable timings, compare `control_batch_cpu_mad_pct` in `series.csv` with `control_cpu_mad_pct`. The first measures variation inside one process and the second compares independent rounds. `control_batch_cpu_gap_pct` shows how much the median CPU time shifted between the early and late batches. The same three columns are available for the candidate. A blank value means fewer than five eligible triplets.

Allow memory for up to 15 processes per worker on the default rotating schedule. With `--retry-window 12`, retries after a noisy series can use 36 processes. The first five eligible rounds determine the timing. Additional rounds provide an independent stability check on the full window. An unstable window triggers another retry within the same limit.

The default `--boundary snapshot` includes sizing, allocation, parsing, delta history and cleanup. The main input is already in memory. Use `--boundary prepared` to measure just the repeated read with prepared buffers. Packed mode uses the ordinary path where no packed alternative exists. Both modes check the entire list.

Each invocation of `compare-native.py` compiles the benchmark once. The first comparison keeps the executable in its own output directory. Later modes and revisions receive separate copies and verify their hashes before use. A different executable, compiler choice or batch configuration invalidates the run. The report names any field that differed between completed comparisons, including `sha256.runner`.

The default `--storage both` runs the two checks independently and writes a joint `result.json` alongside the `ordinary` and `packed` reports. Both must pass with the same input hashes, binaries, output fingerprints and settings. Select `--storage ordinary` or `--storage packed` for one diagnostic run.

Use `--require-faster` for a lower sum of median times across the corpus. Repeat `--require-faster-on list.txt` to require an improvement in each named group independently. Each text file lists one fixture name per line. These groups can overlap and leave all per-manifest checks in effect. The exit code is 0 for success, 2 for inconclusive timing and 1 for a failed comparison. See [native optimization](../../docs/native-optimization.md) for the measurement rules.

With `--storage both`, open `storage-modes.csv` for one row per build and manifest. Positive memory deltas mean the packed mode used more bytes. Check the workload names before comparing times. The two modes are measured separately. Time differences are omitted for missing or inconclusive timings.

When only one storage mode uses the changed code, choose the group before running the comparison. With `--storage both --require-packed-faster-on signed.txt`, the sum of medians for that group must decrease in packed storage. Use `--require-ordinary-faster-on` for ordinary storage. Both modes still measure every input, check outputs and memory, and reject slowdowns and inconclusive timings. Each `result.json` lists the groups that must improve under `required_speedups`.
