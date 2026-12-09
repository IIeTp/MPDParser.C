#ifndef MPD_CURL_H
#define MPD_CURL_H

#include <curl/curl.h>
#include <stdint.h>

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

#endif
