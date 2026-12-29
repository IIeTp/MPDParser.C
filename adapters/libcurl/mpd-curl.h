#ifndef MPD_CURL_H
#define MPD_CURL_H

#include <curl/curl.h>
#include <stdint.h>

#include "mpd-hls-remote.h"

typedef struct {
    uint8_t *bytes;
    int32_t length;
    char *effective_url;
    int32_t url_length;
} mpd_curl_manifest;

// Fetch one complete HTTP(S) manifest after the application initializes libcurl.
// max_bytes bounds the decoded response body. The body is a byte span; the
// effective URL is NUL-terminated. Release any prior result before reusing it.
// On error the result is empty. The caller owns a successful result.
CURLcode mpd_curl_fetch_manifest(const char *url, int32_t max_bytes, mpd_curl_manifest *result);
void mpd_curl_release_manifest(mpd_curl_manifest *manifest);

typedef struct {
    int32_t max_bytes;
    CURLcode last_error;
} mpd_curl_playlist_context;

// Keep context alive during the remote parse. last_error records the most
// recent request, with details available when the parser reports a load error.
mpd_hls_playlist_loader mpd_curl_make_playlist_loader(mpd_curl_playlist_context *context);

typedef struct mpd_curl_async_context mpd_curl_async_context;

// One context per active operation. Finish or cancel the operation before
// destroying its context. Wait is optional when using a nonblocking loop.
mpd_curl_async_context *mpd_curl_async_create(int32_t max_bytes);

// Prefer one HTTPS connection for concurrent requests to the same authority.
// Wait for TLS negotiation before opening further connections. HTTP/1.1 still
// works, but its additional connections may start one handshake later.
mpd_curl_async_context *mpd_curl_async_create_multiplexed(int32_t max_bytes);

// Give another operation its own slots on the same connection pool, with the
// same per-response limit. Drive all peers on one thread. Advance each pending
// operation before waiting once on any peer. Destroy peers in any order.
mpd_curl_async_context *mpd_curl_async_share(mpd_curl_async_context *peer);
mpd_hls_async_loader mpd_curl_make_async_loader(mpd_curl_async_context *context);
CURLMcode mpd_curl_async_wait(mpd_curl_async_context *context, int32_t timeout_ms);
void mpd_curl_async_destroy(mpd_curl_async_context *context);

#endif
