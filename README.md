# MPDParser.C

The C23 library parses MPEG-DASH and HLS as UTF-8 and returns C records in caller-owned buffers. Seekable inputs are supported for DASH and complete HLS media playlists. Source offsets count bytes. Tracks, URLs and text fields can borrow slices of the input while numerical fields use fixed-width integers and doubles.

Include [mpdparser.h](native/MPDParser.C/mpdparser.h) from a C23 application. For seekable DASH input use **mpd_dash_read_source_snapshot_utf8** and **mpd_dash_plan_source_track_utf8**. For DASH bytes already in memory use **mpd_dash_read_snapshot_utf8** and **mpd_dash_plan_snapshot_track_with_list_utf8**. For ready HLS data use **mpd_hls_read_streamed_master_utf8** for master playlists and **mpd_hls_read_compact_media_utf8** for media playlists. Binary index kernels are available in the same DLL.

For a complete seekable HLS media playlist with long media or part URLs, use **mpd_hls_prepare_packed_media_source_utf8** and **mpd_hls_read_prepared_packed_media_source_utf8** to build packed output from a bounded input window. For a complete playlist with `EXT-X-DEFINE`, use the corresponding **with_context** functions to expand one input block at a time. Allocate the result workspace from the prepared storage sizes. The source and preparation buffers can be released after a successful read. Apply delta updates with **mpd_hls_read_packed_media_utf8** and the previous snapshot.

To consume a complete HLS media playlist row by row, call **mpd_hls_prepare_media_source_utf8** and **mpd_hls_visit_prepared_media_source_utf8**. Callbacks receive complete segment and finalized part URLs. The parser reuses URL buffers and keeps only pending parts and playlist metadata.

Use **mpd_hls_visit_media_source_with_context_utf8** for row-by-row HLS playback with `EXT-X-DEFINE`, including imported and query variables.

Use **mpd_hls_visit_prepared_media_source_with_metadata_utf8** to receive MAP and KEY records through callbacks. Segment and part references use the same ordinals as the metadata callbacks.

Use **mpd_hls_visit_media_source_with_declarations_utf8** for a complete seekable media playlist with many `EXT-X-DATERANGE` declarations. It indexes source offsets and emits each merged declaration in output order after the segment and part callbacks.

Use **mpd_hls_visit_delta_source_utf8** with a prepared complete playlist as the history source. It replays the skipped rows before reading new rows. Both inputs can share the same source buffers.

If either playlist uses `EXT-X-DEFINE`, use **mpd_hls_visit_delta_source_with_context_utf8**. Prepare history that uses variables with **mpd_hls_prepare_media_source_with_context_utf8**. Each input resolves its own variables, and both can reuse the same expansion buffers.

For seekable DASH segment lists with up to 256 distinct packed URLs, **mpd_dash_plan_stream_dictionary_list_track_utf8** stores each URL once and uses one byte per selected row to reference it. Use the dictionary point or visitor function to read the result. For lists that exceed the dictionary limit, retry with **mpd_dash_plan_stream_compact_ranges_track_utf8**.

To consume a DASH `SegmentList` with bounded URL storage, call **mpd_dash_read_stream_snapshot_utf8** and **mpd_dash_visit_stream_list_track_utf8**. Each callback receives the resolved URL and byte range in plan order. The visitor uses eight-byte index slots and reuses the same URL buffer across callbacks.

Use **mpd_dash_visit_stream_list_fragments_utf8** with a bounded source snapshot to consume long literal relative URLs in pieces. The fragments carry byte offsets within the resolved URL, and the segment metadata preserves the selected row's byte range and ordinal.

## NuGet

Download `MPDParser.C` from the GitHub release or the [public NuGet feed](https://iietp.github.io/MPDParser.C/index.json). Extract the package as a ZIP and use its C headers and native library. Builds are available for Windows and Linux (glibc) on x64 and ARM64.

The **Publish Release** workflow builds and tests the native package, publishes it to the authenticated `https://nuget.pkg.github.com/IIeTp/index.json` source, attaches it to the GitHub release, and updates the public feed. [C package layout](packaging/NuGet.md) · [GitHub releases](https://github.com/IIeTp/MPDParser.C/releases)

For remote HLS, pass a URL and an asynchronous loader to `mpd_hls_remote_start_utf8`. It loads the master and requests up to four media playlists at a time. In the [optional libcurl adapter](docs/native-port.md#downloading-manifests), use `mpd_curl_async_create_multiplexed` to prefer HTTP/2 connection reuse and `mpd_curl_async_share` to share a pool across operations. For byte-based DASH and HLS calls, pass the response body and effective URL.

Use [`mpd_read_manifest_batch_utf8`](native/MPDParser.C/README.md#parallel-manifest-parsing) to parse independent DASH and HLS manifests in parallel. Supply the inputs, separate workspaces and a worker limit. The call returns after every request has a status.

For deferred selection in a C application, create an HLS session with `mpd_hls_session_create`. Load the catalog, select logical tracks and start their requests with `mpd_hls_session_begin_load`. The session handles expiry, caching and delivery alternatives. See the [C session API](native/MPDParser.C/README.md#hls-sessions).

## Build and verify on Windows

Use Clang and LLD with the Win64 target. Supply the LLVM path and your output directory to the build script. The corpus test uses Python 3 to prepare the historical DASH and HLS fixtures and verify the results.

~~~powershell
$llvm = 'C:/llvm-mingw/bin'
$work = Join-Path $PWD '.artifacts'
./native/MPDParser.C/Build-Native.ps1 -LlvmBin $llvm -OutputDirectory "$work/native"

./tools/MPDParser.NativeCorpus/Invoke-Utf8Corpus.ps1 -LlvmBin $llvm -WorkDirectory "$work/corpus" -Candidate "$work/native/mpdparser_c.dll"
~~~

The build emits `mpdparser_c.dll`, `mpdparser_c.pdb` and the C import library `mpdparser.lib`. Pass `-Architecture arm64` to build an ARM64 DLL.

## Build on Linux and macOS

Use CMake and a Clang toolchain with C23 support.

```sh
cmake -S native/MPDParser.C -B .artifacts/native -DCMAKE_C_COMPILER=clang -DCMAKE_BUILD_TYPE=Release
cmake --build .artifacts/native --parallel --target mpdparser_c mpdparser_c_test
```

The shared library is `libmpdparser_c.so` on Linux and `libmpdparser_c.dylib` on macOS. [Native test commands](tools/MPDParser.NativeCorpus/README.md)

Native builds use C23 with `-pedantic-errors` on Windows, Linux and macOS. GitHub Actions runs Cppcheck, Clang Static Analyzer and clang-tidy against the Release CMake compilation database. Any diagnostic from these checks fails the workflow and blocks packaging. The `native-static-analysis` artifact contains the reports and full diagnostic traces.

[Buffer ownership and parser coverage](docs/native-port.md) · [Native corpus verification](tools/MPDParser.NativeCorpus/README.md)
