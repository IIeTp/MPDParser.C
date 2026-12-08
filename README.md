# MPDParser.C

The Win64 C23 library parses MPEG-DASH and HLS as UTF-8 and returns C records in caller-owned buffers. DASH also accepts a seekable source. Source offsets count bytes. Tracks, URLs and text fields can borrow slices of the input while numerical fields use fixed-width integers and doubles.

Include [mpdparser.h](native/MPDParser.C/mpdparser.h) from a C23 application. For seekable DASH input use **mpd_dash_read_source_snapshot_utf8** and **mpd_dash_plan_source_track_utf8**. For DASH bytes already in memory use **mpd_dash_read_snapshot_utf8** and **mpd_dash_plan_snapshot_track_with_list_utf8**. For ready HLS data use **mpd_hls_read_streamed_master_utf8** for master playlists and **mpd_hls_read_compact_media_utf8** for media playlists. Binary index kernels are available in the same DLL.

## Build and verify

Use Clang and LLD with the Win64 target. Supply the LLVM path and your output directory to the build script.

~~~powershell
$llvm = 'C:/llvm-mingw/bin'
$work = Join-Path $PWD '.artifacts'
./native/MPDParser.C/Build-Native.ps1 -LlvmBin $llvm -OutputDirectory "$work/native"

./tools/MPDParser.NativeCorpus/Invoke-Utf8Corpus.ps1 -LlvmBin $llvm -WorkDirectory "$work/corpus" -Candidate "$work/native/mpdparser_c.dll"
~~~

The build emits `mpdparser_c.dll`, `mpdparser_c.pdb` and the C import library `mpdparser.lib`. The native suite verifies resolved plans for every tracked MPD and M3U8 fixture. It also checks malformed input, buffer boundaries, DASH live availability and HLS delta updates.

[Buffer ownership and parser coverage](docs/native-port.md) · [Native corpus verification](tools/MPDParser.NativeCorpus/README.md)
