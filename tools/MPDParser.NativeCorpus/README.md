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

The historical catalogs include original LF versions of fixtures also checked in with CRLF. For HLS delta cases, the runner uses a bounded file window to prepare the previous snapshot when the source API supports it. The window is released before the update is parsed.

The Windows and Linux x64 jobs also check the emitted Release code for `find_pair`. The check rejects a per-candidate scalar bit scan inside the SIMD loop and an extra remaining-byte counter updated on each block. It follows control flow in the object, so ordinary register allocation and block layout changes can pass. Run `python ../check-native-disassembly.py --objdump <llvm-objdump> <dash-xml Release object>` to check a local x64 build.

Run the Native CI workflow with `measure_performance` to measure every manifest on the four GitHub-hosted runners. A stable `release_version` also enables measurement. The timing pass measures repeated native snapshot reads with the input and buffers already in memory. For a delta playlist it times the update with the previous snapshot already parsed. Its report lists the input buffer and active heap workspace separately. The verification pass records the peak heap while comparing multiple parser paths and can retain several outputs at once. The `manifest-report` artifact includes the four-platform CSV and the Linux x64 table used in the release notes.
