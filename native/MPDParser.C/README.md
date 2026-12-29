# Win64 C23 ABI

Build-Native.ps1 compiles the DASH, HLS and media index translation units and uses LLD to link mpdparser_c.dll and mpdparser.lib. Include mpdparser.h for the API declarations. The text ABI uses byte offsets and fixed-width integer fields. The DLL is freestanding and the caller provides all input, output and scratch storage.

- dash-c covers XML lexing and qualified names, catalog and address selection, timelines, URL validation and compiled template rendering.
- hls-c covers line and event recognition, attributes, media and master records, byte ranges, variable contexts, encryption, codec fields and LL-HLS declarations.
- media-c covers MP4 boxes, MP4 init, SIDX, PSSH and WebM cues.

Link the import library from this build and use its headers together. Rebuild consumers when updating the DLL because the DASH planning and HLS workspace layouts have changed.

## Parallel manifest parsing

Include `mpdparser.h` and fill one `mpd_manifest_request` per input. The following example reads an MPD and an HLS media playlist together. Supply workspaces sized for the corresponding single reads.

```c
#include "mpdparser.h"

int32_t read_pair(const uint8_t *xml, int32_t xml_length, const mpd_dash_workspace *dash,
    const uint8_t *playlist, int32_t length, const uint8_t *url, int32_t url_length,
    const mpd_hls_compact_workspace *media, mpd_dash_snapshot *mpd,
    mpd_hls_compact_snapshot *hls, int32_t status[2])
{
    mpd_manifest_request jobs[] = {
        {.kind = MPD_MANIFEST_DASH, .source = xml, .length = xml_length,
         .dash = {.max_items = INT32_MAX, .workspace = dash, .result = mpd}},
        {.kind = MPD_MANIFEST_HLS_MEDIA, .source = playlist, .length = length,
         .effective_url = url, .url_length = url_length,
         .media = {.workspace = media, .result = hls}}
    };
    int32_t workers = mpd_read_manifest_batch_utf8(jobs, 2, 2);
    if (workers > 0) {
        status[0] = jobs[0].status;
        status[1] = jobs[1].status;
    }
    return workers;
}
```

| Request kind | Fields | Reader |
| --- | --- | --- |
| `MPD_MANIFEST_DASH` | `dash` | `mpd_dash_read_snapshot_utf8` |
| `MPD_MANIFEST_DASH_SPARSE` | `dash` | `mpd_dash_read_sparse_snapshot_utf8` |
| `MPD_MANIFEST_HLS_MASTER` | `master` | `mpd_hls_read_streamed_master_utf8` |
| `MPD_MANIFEST_HLS_MEDIA` | `media` | `mpd_hls_read_compact_media_utf8` |
| `MPD_MANIFEST_HLS_PACKED` | `media`, including `storage` | `mpd_hls_read_packed_media_utf8` |

Set `effective_url` and `url_length` for HLS. Each request uses its reader's sizing, ownership and status rules. Keep input bytes and any borrowed storage alive for the lifetime of the resulting views. Give each request its own writable buffers, including variable expansion, nesting, URL scratch and result objects. Independent requests may share read-only inputs. Schedule a live update that depends on another result in a subsequent call.

The call waits for completion and preserves array order. Inspect each `status` independently, including positive reuse statuses. An unknown kind sets that request's status to `MPD_MANIFEST_INVALID`. An invalid batch argument returns `MPD_MANIFEST_INVALID` without modifying requests. A valid empty batch returns zero.

The return value for a nonempty batch counts workers including the caller. A positive limit of one runs on the calling thread. The library starts at most `min(count, max_workers, MPD_MANIFEST_MAX_WORKERS) - 1` additional threads per call. The current cap is 32 workers. If the OS cannot create another thread, the available workers finish all remaining reads. Log callbacks may overlap. The Linux and macOS builds use POSIX threads. The Windows DLL imports thread functions from Kernel32.

For small inputs, thread startup can cost more than the work it saves. A worker limit bounds thread resources. To bound input and workspace memory too, submit smaller batches and release results when their views are no longer needed.

## Logging

Call `mpd_log_set_callback` to route messages to your application and `mpd_log_set_level(MPD_LOG_DEBUG)` to change the process-wide threshold. The numerical levels and filtering follow [FFmpeg's log levels](https://ffmpeg.org/ffmpeg.html). The initial threshold is `MPD_LOG_INFO`. Output starts disabled. Pass NULL to detach the sink, or use `MPD_LOG_QUIET` to mute it while keeping it installed. Callback calls can overlap. Keep replaced callbacks valid until concurrent parser calls finish. Copy the message if it must survive the callback.

For stderr output, include `mpd-log-stderr.h` in the C application and call `mpd_log_set_callback(mpd_log_write_stderr)`. The sink uses the application's stdio. The parser DLL remains freestanding.

| Level | What it reports |
| --- | --- |
| `error` | An operation failed. Examples include invalid DASH XML, missing HLS headers, exhausted alternatives, malformed MP4 boxes and corrupt indexes. |
| `warning` | Processing can continue or be retried. Examples include discarded optional HLS timing, removal of invalid XML control bytes, a failed child playlist and delta history that requires a full reload. |
| `info` | User-visible HLS session changes such as publishing a new catalog or switching a track to another source. |
| `verbose` | Parser decisions such as buffering an MPD after streaming projection, ignoring a stale HLS update or grouping alternate sources. |
| `debug` | Successful reads and their track, segment or index counts, selected DASH addressing, and child requests with their track and slot. |
| `trace` | Sizing probes, caller-owned buffer shortages, and expected misses when probing for an index or a compact representation. |

`fatal` and `panic` remain available as thresholds. Ordinary input and workspace failures return a status to the caller. Lexers, URL writers, timing helpers, individual segments and box payload helpers are covered by diagnostics at the enclosing operation. Warnings for malformed HLS fields are emitted once per category in a playlist. Messages use tag names, ordinals and numeric counts. They omit URLs, query values, keys and input text.

## HLS sessions

Include `mpd-hls-session.h`. Create a session with an absolute URL, an asynchronous loader and an allocator. Drive the session from one thread using a monotonic time in milliseconds. Use `mpd_hls_session_begin_catalog` first. While it returns `MPD_HLS_REMOTE_PENDING`, call `mpd_hls_session_advance` when transport progress is available. The catalog exposes logical track groups and their original source indices. Read a group's metadata with `mpd_hls_streamed_master_track` and test rendition-group membership with `mpd_hls_session_tracks_related`.

Pass the catalog generation and selected track IDs to `mpd_hls_session_begin_load`. The session requests only the selected URLs, groups duplicate requests and shares the selected variant's playlist with its embedded renditions. The loader's slot limit is `MPD_HLS_REMOTE_PARALLEL`. Each result points to a native compact snapshot that can be read using the existing C row or visitor APIs.

The options configure catalog TTL, media TTL, concurrency, cache size and maximum response size. With automatic media TTL, a VOD playlist uses catalog TTL, and a live playlist uses the part target or half the target duration. Refresh can bypass either TTL. On a segment download failure, call `mpd_hls_session_begin_retry` with the failed source and optional playback position. A replacement becomes active when the position matches, or immediately if no position was requested.

Read borrowed results before starting the next operation. Closing or cancelling an operation releases pending loader slots. Destroy the session to release its cache and catalog. The caller supplies networking, memory allocation and the clock.

## Planning and reading DASH tracks

Use `mpd_dash_plan_snapshot_tracks_utf8` to plan several tracks from one immutable snapshot. Each request selects expanded, compact, or recipe output and supplies its options and workspaces. Supply one temporary array of `mpd_dash_timeline_run` for requests whose `source_runs` is null. Within a batch, the planner can reuse inherited addressing, the inferred period prefix, resolved BaseURL prefixes, and matching timing windows. The cache uses the immutable snapshot and the request inputs for the duration of the call. Keep all completed result arenas alive and separate from the shared scratch. Use the `completed` count to identify valid results if a later request fails.

For dense `SegmentList` manifests, use `mpd_dash_read_sparse_snapshot_utf8` and start with a small XML workspace. Grow the workspace on `MPD_DASH_CAPACITY`. The reader represents consecutive simple `SegmentURL` elements with one record. Other XML stays in the normal index. Track planners consume both forms, including media byte ranges. Keep the UTF-8 input and snapshot workspace alive until planning and any metadata copies finish. Only reuse a previous snapshot from the same reader.

For a seekable input, call `mpd_dash_read_source_snapshot_utf8` with a read-at callback and an input resize callback. The reader loads documents of up to 128 KiB directly. For larger sources it projects eligible `SegmentURL` runs and grows the input block from 16 to 128 KiB when a row needs it. If projection cannot be completed, the reader loads the document in the same input storage. Use `mpd_dash_plan_source_track_utf8` for expanded output from either route. For streamed lists, the affine and compact stream planners can replay the spans into their respective output formats. Keep the source and caller-owned buffers alive until track plans and metadata copies are complete.

Use `mpd_dash_read_stream_snapshot_utf8` and `mpd_dash_visit_stream_list_track_utf8` to consume a projected `SegmentList` without retaining the media URLs. The visitor delivers the same deduplicated order and byte ranges as the ordinary list planner. Allocate a power-of-two table of eight-byte slots for distinct URL and range pairs through the selected endpoint. The URL workspace holds the base, initialization, and up to two media URLs for exact comparison. A visit can report workspace exhaustion or a source error after delivering rows.

Pass null slots and a zero count to try visiting without an index. The visitor checks for strictly increasing numbers at the start of relative filenames before calling the visitor. A list that fails the check can be retried with slots. A long canonical URL can borrow the input block for its callback, with URL workspace still available for exact comparison when needed.

For larger documents with a simple `SegmentTimeline`, the file reader can keep consecutive timeline declarations as a span instead of separate XML tokens. A span still counts each declaration against the planning limit. Keep the snapshot and its bytes alive until the timeline reader or planner finishes.

For successive metadata requests from one snapshot, initialize `mpd_dash_metadata_cache` to zero and call `mpd_dash_track_metadata_cached_utf8`. Keep the previously stored role prefix available. The next output can use the same role buffer or a disjoint slice. Use a separate cache for concurrent calls.

The streamed affine planner also accepts eligible lists with byte ranges. It checks every declaration against the inferred URL groups and range rule, including rows outside a selected window. Its saved recipe reconstructs range presence and inclusive bounds through the existing affine accessors. Use the streamed compact planner on `MPD_DASH_COMPACT_UNSUPPORTED` for layouts that cannot be represented by the recipe.

For irregular byte ranges, the compact range planners accept 8-, 12- or 16-byte range records. Choose a wider layout on `MPD_DASH_RANGE_STORAGE_UNSUPPORTED`. The current list readers decode ranges and URLs from the saved plan. With suffix sharing enabled, the new planners can retain separate immutable anchors for several long URL families. These anchors remain in the result's URL arena. A streamed run reports its largest raw attribute length to help size the plan scratch.

For streamed lists with independent long URLs, the compact range planner can store a Base64URL-alphabet run as six bits per character. It copies the literal parts and falls back to literal storage for individual URLs without a profitable run. The same compact readers reconstruct the exact canonical URL. Supply a separate `max_url_bytes` buffer to the visitor.

For a `SegmentList` with long or repetitive media URLs, use `mpd_dash_plan_packed_list_snapshot_track_utf8`. Allocate media rows and the in-place hash table from the declaration count or selected upper endpoint. Size the five working spans for decoded attributes and complete resolved URLs. The result stores the first resolved media URL and the unshared suffix of each later URL. The URL buffer can grow independently of the row and hash arrays.

Keep the packed result, media rows and URL arena. Release the parser scratch, hash and snapshot once all tracks and their metadata have been read. Use `mpd_dash_write_packed_list_url_utf8` for random access or `mpd_dash_visit_packed_list_segments_utf8` with one reusable output buffer for a sequence. The visitor borrows whole URLs already present in the arena and reuses the bytes of a common prefix when reconstructing successive URLs. Prefix lengths and suffix offsets stay private to the packed representation.

For dense `SegmentList` tracks, `mpd_dash_plan_compact_list_snapshot_track_utf8` writes 12-byte URL rows with an optional parallel range array. Leave the range array empty for range-free tracks. Supply it when accepting byte ranges, including provisional rows before a selected window. The compact result derives the segment number from the selected position. Use `mpd_dash_compact_list_segment` for a single row or `mpd_dash_visit_compact_list_segments_utf8` for a sequence. Both forms use the same URL arena and keep the result independent of the source and parsing scratch.

For a `SegmentList` whose normalized addresses differ in decimal progressions, use `mpd_dash_plan_affine_list_snapshot_track_utf8`. It verifies every URL and only succeeds when at least one field proves all media URLs distinct. The resulting URL arena owns the literals and rules. Read the result through `mpd_dash_affine_list_segment_utf8` or `mpd_dash_visit_affine_list_segments_utf8`. Reserve the ordinary planner's row and hash arrays if an unsupported progression requires a retry. Media byte ranges, late deviations and duplicate URLs select that fallback. Initialization ranges remain in the track plan.

`mpd_dash_plan_affix_list_snapshot_track_utf8` stores a common suffix as well as a shared prefix when both fit the encoded row. It uses the same workspace and readers as the compact list planner. Keep its saved plan and rows together with the URL arena.

Use `mpd_dash_visit_compact_segments_utf8` or `mpd_dash_visit_recipe_segments_utf8` to read a contiguous zero-based range. The compact visitor passes URLs in the stored arena. The recipe visitor reuses the supplied output buffer and can use a separate scratch buffer to bind invariant template text. Both visitors return the callback count or a negative status. Copy any row or URL bytes that must outlive the callback.

For a bounded SegmentList selection, size provisional rows and the hash table for the selection's final one-based ordinal. The reader processes the remaining declarations to enforce limits and validate input. With separate provisional rows, the output array needs room for the selected rows. With in-place rows, provide room for the prefix through that final ordinal.

## HLS playback memory

- Use mpd_hls_measure_expansion_utf8 to size the line, token, edit, variable, decoded-query and expanded-text buffers independently. The sizing call accepts scratch for variable definitions. On MPD_HLS_CAPACITY, retry with the reported number of definitions. A zero expanded-text requirement means the writer can borrow the original source.
- For a staged read, expand first, then release the line, token, edit and variable buffers before building the playback result. Pass the expanded source to the master or media reader. A streamed master references its input until the last track projection.
- A prefixed URL holds an ordinary span or a suffix span whose length is encoded as its bitwise complement. Pass the snapshot prefix and the URL field to mpd_hls_write_prefixed_url_utf8 for the complete URL. A caller can reuse one destination buffer. For a master URL row, combine its offset with the master URL buffer to form the input span.

## Compact media snapshots

Use mpd_hls_measure_media_storage_utf8 for the row counts, run capacities and text budget of a full media playlist. Allocate the segment and part run arrays using segment_runs and part_runs. Pass the same measurement through workspace.storage with the measured capacities. A playlist with one URL per row type can omit the URL offset array. Each part run stores the number of superseded rows at its start. Read a row, its flags and its URL with mpd_hls_write_compact_media_row_utf8.

Varying durations can use a separate exact representation in the text arena. A proven period stores one cycle. A small palette stores exact double values and packed indexes. If all consecutive double bit patterns have one of two adjacent steps, each block of 128 rows stores an exact first value and one bit per transition. When exact decimal numerators fit a shared scale and span at most 65,535, the arena can store 16-bit offsets from the minimum and reproduce the original binary64 division. The sizing pass verifies each accepted encoding. Other dense arrays store a shared high byte once when possible or store all eight bytes per value. The measured duration bytes are included in text_bytes. Keep the text arena as long as any current or retained row refers to it.

Pass an expansion workspace and one line buffer to mpd_hls_read_compact_media_utf8 to apply DEFINE as media is read. The expanded destination and the line, token and edit tables in the expansion workspace are unused. Release the input and line scratch after success. Keep the caller-owned result buffers while using the view.

A compact delta can borrow segment and part spans directly from earlier buffers. Keep each referenced run, URL and text buffer until the latest view stops referencing it. A delta has its own history descriptor table, so earlier descriptors and snapshot headers can be released independently. The delta retains the required keys and maps, applies date-range removals and updates, and records which retained parts have been superseded.

## Packed media and master snapshots

Use mpd_hls_measure_packed_media_utf8 for large media playlists and delta updates. It selects a representation separately for complete segments and parts. The plan includes the byte arena size, counts for ordinary URL offsets, run capacities and the history_spans capacity for retained segments and parts. Row and run counts reserve new rows only. Supply the same source, base URL, variable options and previous view to mpd_hls_read_packed_media_utf8. Release the input UTF-8, plan and replay workspace after a successful read. Keep the result arenas and any buffers referenced by retained rows while using the snapshot.

Use `mpd_hls_write_compact_media_row_utf8` to read one packed or ordinary URL and its optional row fields. For consecutive rows, use `mpd_hls_visit_compact_media_rows_utf8` with a reusable URL buffer. It traverses timing runs and retained history in order and reuses the decoded URL layout. Each callback receives the ordinal and the URL length. Set `include_fields` to receive the timing and range fields. The callback may stop the traversal by returning false. Copy any URL bytes or row fields you need to keep past the callback.

Use `mpd_hls_prepare_media_source_utf8` with `mpd_hls_visit_prepared_media_source_utf8` to consume a complete seekable playlist directly. Size the part workspace for the largest group that can be pending before a matching segment or discontinuity. The visitor emits the finalized part flags and supplies complete URLs during callbacks. The result retains playlist metadata in the live workspace.

Packed media keeps the URL data in its own workspace. Shared prefixes, suffixes and numeric recipes reduce repetition. Query tokens can store hexadecimal pairs in one byte or four Base64URL characters in three bytes. This also applies when other URL bytes vary between rows. Similar row lengths share a length baseline and one offset per 32 rows. The packed reader can release the input after success.

For a master playlist, mpd_hls_measure_master_storage_utf8 reports track and URL capacities. Allocate track references and URL storage for mpd_hls_read_streamed_master_utf8. mpd_hls_streamed_master_track projects each track from its reference and declaring line. Keep the source, references and URL workspace alive while using the result. Call mpd_scan_hls_events_utf8 for explicit raw event inspection.
