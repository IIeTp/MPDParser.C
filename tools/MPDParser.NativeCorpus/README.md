# Native manifest corpus

The C23 runner checks UTF-8 input against a native parser library. It covers tracked MPD and M3U8 fixtures, generated 32,768-row timelines and ranged playlists, a 4 MiB XML comment, Unicode, BOM, malformed input, and guarded buffer tails.

The corpus checks resolved DASH plans, compact and recipe parity, streamed HLS master tracks, and parity between compact and packed HLS media using the measured run capacities. It also checks DASH snapshot refreshes and live windows, HLS delta updates with retained keys and parts, date-range changes, and variable expansion.

~~~powershell
./Invoke-Utf8Corpus.ps1 -LlvmBin $llvm -WorkDirectory "$work/corpus" -Candidate "$work/native/mpdparser_c.dll"
./Invoke-StandaloneChecks.ps1 -LlvmBin $llvm -BuildDirectory "$work/native" -WorkDirectory "$work/checks"
~~~

On Linux and macOS, build both CMake targets `mpdparser_c` and `mpdparser_c_test`. Set `$library` to the built `libmpdparser_c.so` or `libmpdparser_c.dylib` and `$clang` to the same Clang executable used to build the library.

~~~powershell
./Invoke-Utf8Corpus.ps1 -Compiler $clang -WorkDirectory "$work/corpus" -Candidate $library
./Invoke-StandaloneChecks.ps1 -Compiler $clang -BuildDirectory $build -WorkDirectory "$work/checks"
~~~

The standalone `*-check.c` sources exercise individual API contracts. Checks declared with `test_main` load the shared library. Other checks link the Windows build objects or the CMake test archive, which also provides the private functions used by the internal HLS expansion check.

Pass `-MemoryCsv` and `-ProcessMemoryCsv` to collect memory measurements alongside `corpus-native.csv`. The per-fixture report counts live requested payload bytes for the input buffer and corpus workspaces, including buffers used to compare parser paths. The source and remaining heap peaks may occur at different points. The process report covers peak resident memory for the entire corpus runner, including the loaded library, allocator, and stack. On Linux it reads `VmHWM` from `/proc/self/status` to measure the current address space.

GitHub Actions compares corpus rows on Windows and Linux on x64 and ARM64 and publishes the matching results and memory measurements in the `manifest-report` artifact.

Run the Native CI workflow with `measure_performance` to measure every manifest on the four GitHub-hosted runners. A stable `release_version` also enables measurement. The timing pass measures repeated native snapshot reads with the input and buffers already in memory. Its report lists the input buffer and active heap workspace separately. The verification pass records the peak heap while comparing multiple parser paths and can retain several outputs at once. The `manifest-report` artifact includes the four-platform CSV and the Linux x64 table used in the release notes.
