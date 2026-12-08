# Native manifest corpus

The C23 runner checks UTF-8 input against the current Win64 DLL. It covers tracked MPD and M3U8 fixtures, generated 32,768-row timelines and ranged playlists, a 4 MiB XML comment, Unicode, BOM, malformed input, and guarded buffer tails.

The corpus checks resolved DASH plans, compact and recipe parity, streamed HLS master tracks, and parity between compact and packed HLS media using the measured run capacities. It also checks DASH snapshot refreshes and live windows, HLS delta updates with retained keys and parts, date-range changes, and variable expansion.

~~~powershell
./Invoke-Utf8Corpus.ps1 -LlvmBin $llvm -WorkDirectory "$work/corpus" -Candidate "$work/native/mpdparser_c.dll"
~~~

The standalone `*-check.c` sources exercise individual API contracts. Compile the checks with the native header directory on the include path. Link checks with `main` to `mpdparser.lib` and run them beside the DLL. Compile checks with `wmain` with `-municode` and pass the absolute DLL path as their argument.

The internal expansion replay check also needs the HLS header directory and the build objects `hls-context-c.obj`, `hls-variable-expansion-c.obj` and `hls-variables-c.obj`.
