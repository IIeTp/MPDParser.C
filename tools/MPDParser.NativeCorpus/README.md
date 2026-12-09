# Native manifest corpus

The C23 runner checks UTF-8 input against a native parser library. It covers tracked MPD and M3U8 fixtures, generated 32,768-row timelines and ranged playlists, a 4 MiB XML comment, Unicode, BOM, malformed input, and guarded buffer tails.

The corpus checks resolved DASH plans, compact and recipe parity, streamed HLS master tracks, and parity between compact and packed HLS media using the measured run capacities. It also checks DASH snapshot refreshes and live windows, HLS delta updates with retained keys and parts, date-range changes, and variable expansion.

Every manifest has a content fingerprint in [expected-content.csv](expected-content.csv). The fingerprint follows the public data in output order, including track metadata, resolved URLs, segment times, ranges, and HLS keys and declarations. The reference was captured from the verified native corpus at commit `87792a9`. The standalone DASH and HLS checks also verify hand-derived values from their manifests. Review affected results before updating fingerprints for an intentional change.

~~~powershell
./Invoke-Utf8Corpus.ps1 -LlvmBin $llvm -WorkDirectory "$work/corpus" -Candidate "$work/native/mpdparser_c.dll"
./Invoke-StandaloneChecks.ps1 -LlvmBin $llvm -BuildDirectory "$work/native" -WorkDirectory "$work/checks"
~~~

Check the manifest fingerprints from a local corpus run with `python ../summarize-native-corpus.py --check-content "$work/corpus/corpus-native.csv"`. Native CI runs this check on the shared report and compares the full results from all four platforms.

On Linux and macOS, build both CMake targets `mpdparser_c` and `mpdparser_c_test`. Set `$library` to the built `libmpdparser_c.so` or `libmpdparser_c.dylib` and `$clang` to the same Clang executable used to build the library.

~~~powershell
./Invoke-Utf8Corpus.ps1 -Compiler $clang -WorkDirectory "$work/corpus" -Candidate $library
./Invoke-StandaloneChecks.ps1 -Compiler $clang -BuildDirectory $build -WorkDirectory "$work/checks"
~~~

The standalone `*-check.c` sources exercise individual API contracts. Checks declared with `test_main` load the shared library. Other checks link the Windows build objects or the CMake test archive, which also provides the private functions used by the internal HLS expansion check.

Pass `-MemoryCsv` and `-ProcessMemoryCsv` to collect memory measurements alongside `corpus-native.csv`. The per-fixture report counts live requested payload bytes for the input buffer and corpus workspaces, including buffers used to compare parser paths. The source and remaining heap peaks may occur at different points. The process report covers peak resident memory for the entire corpus runner, including the loaded library, allocator, and stack. On Linux it reads `VmHWM` from `/proc/self/status` to measure the current address space.

GitHub Actions compares corpus rows on Windows and Linux on x64 and ARM64 and publishes the matching results and memory measurements in the `manifest-report` artifact. The CI corpus includes 68 additional DASH inputs and covers every distinct input from the 108 historical DASH cases.

The [historical catalog](historical-dash.csv) records the source, size and SHA-256 of each additional input. The materializer fetches the MPEG examples from the pinned commit, generates deterministic synthetic files and reads the remaining fixtures from the ZIP. The ZIP includes five synthetic fixtures and two fixed-clock DASH-IF LiveSim2 outputs. [MPEG examples](https://github.com/MPEGGroup/DASHSchema/tree/cc941bd4e2e4fb3ea6c7b1c37d3d5edf2ef3fbfe) · [DASH-IF LiveSim2](https://github.com/Dash-Industry-Forum/livesim2).

~~~powershell
python ./materialize_historical_dash.py --output "$work/historical"
./Invoke-Utf8Corpus.ps1 -Compiler $clang -WorkDirectory "$work/corpus" -Candidate $library -HistoricalFixtures "$work/historical/additional.tsv"
python ../summarize-native-corpus.py --check-content "$work/corpus/corpus-native.csv" --historical
~~~

The Windows and Linux x64 jobs also check the emitted Release code for `find_pair`. The check rejects a per-candidate scalar bit scan inside the SIMD loop and an extra remaining-byte counter updated on each block. It follows control flow in the object, so ordinary register allocation and block layout changes can pass. Run `python ../check-native-disassembly.py --objdump <llvm-objdump> <dash-xml Release object>` to check a local x64 build.

Run the Native CI workflow with `measure_performance` to measure every manifest on the four GitHub-hosted runners. A stable `release_version` also enables measurement. The timing pass measures repeated native snapshot reads with the input and buffers already in memory. Its report lists the input buffer and active heap workspace separately. The verification pass records the peak heap while comparing multiple parser paths and can retain several outputs at once. The `manifest-report` artifact includes the four-platform CSV and the Linux x64 table used in the release notes.
