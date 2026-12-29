# Native manifest records

The DASH and HLS APIs accept UTF-8 bytes and caller-owned workspaces. Supply the effective manifest URL after redirects. A DASH live projection also accepts the current UTC time. The resulting records already contain resolved URLs, segments, ranges and live state for presentation.

## Downloading manifests

Pass the UTF-8 response body and final URL from your HTTP client to the parser. The [optional libcurl adapter](../adapters/libcurl) provides this pair through `mpd_curl_fetch_manifest`. Add `adapters/libcurl` with CMake and link the `mpdparser_curl` target, or compile `mpd-curl.c` into your application and link your own libcurl. The adapter requires libcurl 7.85 or newer. The native parser and its NuGet package are independent of this target.

For remote HLS, **mpd_hls_remote_start_utf8** takes the manifest URL and an asynchronous loader. Call **mpd_hls_remote_advance** from the application's event loop until the operation completes. The parser requests the master and all of its referenced media playlists, with up to four children outstanding. The observer receives media results in master order and can inspect the master through a separate callback. A root media playlist goes straight to the media callback.

The loader's start callback starts a transfer and consumes the request URL during the call. Its poll callback advances I/O and reports pending, completion or a load error. The parser calls close exactly once per started slot, including cancellations. The bytes and effective URL returned by the loader stay valid until close. Use **mpd_hls_remote_cancel** to release pending transfers without invoking the observer. The operation must be finished or cancelled before releasing the workspace and loader.

The libcurl adapter uses the multi API. Choose a connection strategy when creating the loader.

- Use `mpd_curl_async_create_multiplexed` for HTTPS servers that support HTTP/2. Requests to the same host and port wait for the first TLS handshake so libcurl can use one connection. If the server negotiates HTTP/1.1, libcurl can start more connections before the first response arrives. That first handshake can add latency on HTTP/1.1.
- Use `mpd_curl_async_create` to start all connections immediately, for example on a known HTTP/1.1 server. This mode can still reuse an established HTTP/2 connection.

HTTP/2 requires support from both libcurl and the server. Stream limits, redirects and different origins can require additional connections. Both modes keep TLS certificate verification enabled.

Initialize libcurl once in the application. This example uses a bounded wait between advances. In an event loop, schedule the next advance when ready.

```c
mpd_curl_async_context *transport = mpd_curl_async_create_multiplexed(8 * 1024 * 1024);
if (transport) {
    mpd_hls_async_loader loader = mpd_curl_make_async_loader(transport);
    mpd_hls_remote_operation operation = {0};
    int32_t status = mpd_hls_remote_start_utf8(url, url_length, &loader, &workspace, &observer, &operation);
    while (status == MPD_HLS_REMOTE_PENDING) {
        status = mpd_hls_remote_advance(&operation);
        if (status == MPD_HLS_REMOTE_PENDING && mpd_curl_async_wait(transport, 1000) != CURLM_OK) {
            mpd_hls_remote_cancel(&operation);
            status = MPD_HLS_REMOTE_LOAD_FAILED;
        }
    }
    mpd_curl_async_destroy(transport);
}
```

Provide master tracks and URL storage, one scratch buffer for a complete child URL, and one reusable media workspace. The observer can consume each media snapshot before the next result. For variable substitution use separate master and media expansion workspaces. A failed child is reported with its status and a null snapshot. Returning zero continues with the next child.

For several simultaneous operations or HLS sessions, create the first context with either strategy and each additional one with `mpd_curl_async_share(first)`. Check each return value for `NULL` and make a separate loader for each context. Each has independent request slots and inherits the same per-response byte limit. The limit of four children applies per operation. To fetch only selected tracks, use [HLS sessions](../native/MPDParser.C/README.md#hls-sessions).

Drive all contexts sharing a pool on one thread. Advance each pending operation once, then call `mpd_curl_async_wait` once on any live context if work remains. Polling one loader also drives transfers for its peers. Finish or cancel each operation before destroying its context. Contexts may be destroyed in any order. The last one closes the pool. If your application already has a pooled HTTP client, implement `mpd_hls_async_loader` with that client.

**mpd_hls_parse_url_utf8** is available for synchronous callers with an explicit fetch flag and optional track selection. The loader returns UTF-8 bytes and the effective URL for each request.

The libcurl adapter supplies a compatible loader with `mpd_curl_make_playlist_loader`.

```c
mpd_curl_playlist_context transport = {.max_bytes = 8 * 1024 * 1024};
mpd_hls_playlist_loader loader = mpd_curl_make_playlist_loader(&transport);
int32_t status = mpd_hls_parse_url_utf8(url, url_length, true, &loader, &workspace, &visitor);
```

Provide master tracks and URL storage in the workspace, selection bytes when using a selector, and one reusable media workspace for child results. For variable substitution use separate master and media expansion workspaces. The parser passes the expanded master variables to child `EXT-X-DEFINE:IMPORT`. A child failure reaches the media callback with its status and a null snapshot. Returning zero continues with the next selected track. A loader that shares repeated URLs can reuse the same downloaded body across requests.

Initialize libcurl once in the application with `curl_global_init`. Each adapter call fetches one HTTP(S) document, follows up to five redirects and enforces the caller's byte limit on the decoded body. The adapter returns a libcurl status code. The byte limit returns `CURLE_FILESIZE_EXCEEDED`, and the caller releases a successful result with `mpd_curl_release_manifest`.

```c
#include "mpd-curl.h"
#include "mpdparser.h"
#include <stdio.h>

static void measure_hls_master(const char *url)
{
    mpd_curl_manifest manifest;
    CURLcode download = mpd_curl_fetch_manifest(url, 8 * 1024 * 1024, &manifest);
    if (download != CURLE_OK) {
        fprintf(stderr, "%s\n", curl_easy_strerror(download));
        return;
    }

    mpd_hls_master_storage size;
    int32_t parsed = mpd_hls_measure_master_storage_utf8(
        manifest.bytes, manifest.length,
        (const uint8_t *)manifest.effective_url, manifest.url_length, &size);
    if (parsed == 0)
        printf("%d HLS tracks\n", (int)size.tracks);
    mpd_curl_release_manifest(&manifest);
}
```

Keep the downloaded bytes alive while a DASH snapshot or streamed HLS master refers to them. To play an HLS variant, fetch its resolved media-playlist URL and use that response's own final URL for the media parser. When a child uses `EXT-X-DEFINE:IMPORT`, pass the master variables to its expansion options.

## DASH

For a seekable source, call **mpd_dash_read_source_snapshot_utf8** with read-at and resize callbacks. Use **mpd_dash_plan_source_track_utf8** to build the expanded plan. Pass the current input and capacity from the source workspace for list replay. The source and XML records must stay alive until planning and metadata copies finish.

For UTF-8 already in memory, use the following calls.

1. Call **mpd_dash_read_snapshot_utf8** with the input and, when available, the previous snapshot. Status 1 means the input and parse limits match and the previous view was reused. A changed MPD replaces the previous view after a successful parse. Keep the two input and record stores separate while the previous view is in use.
2. Use **mpd_dash_plan_snapshot_track_with_list_utf8** with the selected track ordinal. Supply the list workspace for SegmentList and pass NULL for other addressing modes. The plan applies MPD, Period, AdaptationSet and Representation BaseURLs in order. It returns the selected media references and separate initialization and index locations. The URL offsets refer into the plan's URL byte buffer. The plan workspace can be reused for another track after its result is consumed.
3. Set now_utc_ticks to apply the DASH availability window. UTC ticks count 100 ns from 0001-01-01. The planner uses the effective presentation epoch, the period start, the time-shift buffer and the selected availability offsets. A zero clock uses the manifest's declared timing. [DASH-IF timing model](https://dashif.org/Guidelines-TimingModel/#availability)

The plan workspace reserves five equal byte spans in its scratch buffer. Provide enough space for each resolved URL and decoded reference. Other scratch arrays hold template parts, runs and list-deduplication records. Set source_runs to NULL and provide run_capacity entries in runs to read and plan a timeline in one array. Result counts and offsets only describe a successful plan. DASH range endpoints are inclusive.

The direct document reader still exposes XML tokens and track selections. If a valid UTF-8 MPD includes removable XML controls, supply a clean buffer with the original input length as an upper bound. The resulting document view identifies that buffer. XML declarations and a single prolog DOCTYPE are validated. Entity references use XML predefined entities and scalar character references.

Size the token and resolved-name arrays together. Size tracks and namespace scope independently. With a prepared input or clean buffer, `mpd_dash_read_utf8` reports `token_count` after successful lexing, including when namespace scope or track capacity is too small. On capacity failure, a positive `track_count` gives the required track capacity. A positive token count with a zero track count identifies exhausted namespace scope. After a successful snapshot, the nesting and namespace scope arrays are reusable scratch. The snapshot borrows the input, tokens, resolved names and tracks.

For a large, clean UTF-8 input that needs a dense snapshot, the resumable lexer can count tokens in a small reusable buffer before allocating the paired arrays. Add the complete token count from each capacity-limited batch and the final successful count. Use the document reader's normal growth path when the standalone lexer cannot finish, for example on a DOCTYPE or an opening tag larger than the batch.

A same-length change limited to a valid `publishTime` can reuse the previous XML records. The refresh still requires enough output space for those records. The namespace scratch can be sized independently of the token count.

### Lower-memory ready plans

Use `mpd_dash_read_sparse_snapshot_utf8` for plan consumers that can use coalesced timeline and list declarations. This reduces XML record storage for eligible runs while the snapshot continues to borrow the original UTF-8 source. A complete lexical view uses `mpd_dash_read_snapshot_utf8`.

For a supported static UTF-8 manifest, `mpd_dash_stream_compact_utf8` can merge adjacent explicit timeline rows into a smaller MPD. Use the same declaration limit as planning. A positive return gives the new source length. Keep those bytes alive when using the resulting snapshot. A zero return selects the original input. Use the original snapshot path when the consumer needs offsets into the original XML.

For a SegmentTemplate track, call `mpd_dash_plan_compact_snapshot_track_utf8` with a URL buffer and the compact workspace. Provide one URL end slot per selected segment when the URL varies, and room for the clipped timing runs. A constant URL uses its separate location. The result retains eager URL bytes. `mpd_dash_compact_segment` reconstructs any zero-based row from the saved slices. Handle `MPD_DASH_COMPACT_UNSUPPORTED` by using the expanded planner for that track.

For a smaller SegmentTemplate result, use `mpd_dash_plan_recipe_snapshot_track_reusing_runs_utf8`. To initially build a recipe, pass NULL, zero and NULL for the three previous-run arguments. It keeps timing runs, a compiled resolved template and the fixed URLs. Use `mpd_dash_recipe_segment_utf8` with a reusable buffer of `max_url_bytes` bytes when reading a segment. Each call writes the complete UTF-8 URL and can return its timing and number. Keep the saved runs, parts and URL arena alive independently of the temporary rendering buffer. Use the eager compact format when all URL strings need to remain available simultaneously.

For SegmentList, allocate reference rows and hash slots in `mpd_dash_list_plan_workspace` with the counts described in the header. Output uses the expanded segment record. The same entry can reuse the output segment array for temporary references. Set the list workspace's references pointer and capacity to zero and supply its hash table. The segment array must fit the qualifying declarations before deduplication and slicing. The separate reference table is useful when the segment buffer only fits the selected rows.

## HLS

For a ready master playlist, expand DEFINE with **mpd_hls_expand_with_context_utf8** when needed. Use **mpd_hls_measure_master_storage_utf8** for the track and URL capacities, then **mpd_hls_read_streamed_master_utf8**. Read variants, I-frame entries and renditions with **mpd_hls_streamed_master_track**. The caller keeps the source, track table and URL workspace alive. An optional output argument returns the declaring event for one track.

For `strm.yandex.ru`, **mpd_hls_group_yandex_sources_utf8** can project a streamed master into logical tracks with alternative delivery URLs. Allocate one `mpd_hls_source_group`, `mpd_hls_source_ref` and `mpd_hls_source_scratch` slot per original track. The output contains indices into the original tracks and URL rows. Release scratch after grouping. An unparameterized URL comes first within its group when available. Choose an alternative with `next_source` and expand that source's original URL with **mpd_hls_write_prefixed_url_utf8**. Use the chosen source's own attributes and rendition groups. If its media playlist imports variables, pass the expanded master's variable table to the media reader.

The grouping rule compares URL references with a single numeric `redundant` query member omitted and checks the other URL bytes and declaring attributes. Different rendition group names can match when they offer the same renditions in the same order. Requests use the original URL, including its query. Grouping performs no HTTP requests. It is an optional view over the master, and the asynchronous full traversal continues reporting the original declarations.

For on-demand loading, call **mpd_hls_read_streamed_master_utf8** with `urls == NULL`. The same call with no track storage reports the required track count. Build the logical groups with `urls == NULL`, then measure and prepare the shared URL buffer with **mpd_hls_prepare_source_urls_utf8**. Keep the master text and the shared buffer alive. **mpd_hls_write_source_url_utf8** writes the requested source into one reusable buffer for the loader. It takes its query member from the master text and preserves its spelling and position. Single sources and query-only references resolve when requested.

For media playlists and live updates, use **mpd_hls_read_compact_media_utf8** or measure and read with the packed media functions. Both readers process events in bounded batches. The result contains segments, parts, maps, keys and auxiliary declarations with resolved URLs. Allocate run arrays for new rows using the measured `segment_runs` and `part_runs` upper bounds. For the compact reader, pass the sizing result via `workspace.storage`. The text arena budget includes any exact duration storage. Media range ends are exclusive.

After a successful media read, release the UTF-8 input and expansion scratch. For a large local playlist, the input can be a read-only file mapping that is unmapped after the call. A streamed master borrows its original input for track access.

Use **mpd_hls_write_compact_media_row_utf8** to get one segment or part and its complete UTF-8 URL from either media representation.

For a full media playlist without variable expansion or previous state, the packed reader can store a long shared URL prefix or suffix once in the workspace. The sizing call selects this layout when it saves workspace. Keep the measured workspace alive when projecting the complete URLs.

Packed signed URLs can refer to the original source at verified constant offsets. Keep those source bytes while the result or a later delta refers to them.

Pass the previous media snapshot when applying an update. A delta restores the skipped prefix and its parts, carries map, key, time and discontinuity state, marks superseded parts, and applies date-range updates and removals. A missing prefix returns MPD_HLS_LIVE_MISSING_HISTORY, so the caller can supply a full playlist. Keep the output and previous snapshot storage disjoint during the call. A compact delta borrows the referenced rows and text from previous storage until the latest view stops using them. The current input also stays alive while the result uses it. [HLS delta update specification](https://datatracker.ietf.org/doc/html/draft-pantos-hls-rfc8216bis-22#section-6.3.7)

Use **mpd_scan_hls_events_utf8** when the application explicitly needs raw events and source offsets.

## Other native operations

The same DLL includes DASH timeline and grouping helpers, HLS attribute and auxiliary tag decoders, and MP4 SIDX, WebM Cues and fMP4 init readers. These operations receive their input from the caller. The UI can display the resulting UTF-8 spans and fixed numeric fields through its application adapter.

Use **mpd_manifest_track_id_v2_utf8** for track identities and **mpd_resolve_url_utf8** for standalone URL resolution. The SIDX and WebM window readers in [mpd_media.h](../native/MPDParser.C/media-c/mpd_media.h) accept zero and INT32_MAX as their window endpoints for a complete index.
