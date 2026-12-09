#include "mpd-curl.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    uint8_t *bytes;
    size_t length, capacity, limit;
    CURLcode error;
} manifest_transfer;

static size_t append_body(char *bytes, size_t size, size_t count, void *context)
{
    manifest_transfer *transfer = context;
    if (!size || !count)
        return 0;
    if (count > (transfer->limit - transfer->length) / size) {
        transfer->error = CURLE_FILESIZE_EXCEEDED;
        return 0;
    }

    const size_t length = size * count;
    const size_t required = transfer->length + length;
    if (required > transfer->capacity) {
        size_t capacity = transfer->capacity <= transfer->limit / 2 ? transfer->capacity * 2 : transfer->limit;
        if (capacity < required)
            capacity = required;
        uint8_t *grown = realloc(transfer->bytes, capacity);
        if (!grown) {
            transfer->error = CURLE_OUT_OF_MEMORY;
            return 0;
        }
        transfer->bytes = grown;
        transfer->capacity = capacity;
    }
    memcpy(transfer->bytes + transfer->length, bytes, length);
    transfer->length = required;
    return length;
}

CURLcode mpd_curl_fetch_manifest(const char *url, int32_t max_bytes, mpd_curl_manifest *result)
{
    if (!result)
        return CURLE_BAD_FUNCTION_ARGUMENT;
    *result = (mpd_curl_manifest){0};
    if (!url || !*url || max_bytes <= 0)
        return CURLE_BAD_FUNCTION_ARGUMENT;

    CURL *curl = curl_easy_init();
    if (!curl)
        return CURLE_FAILED_INIT;

    manifest_transfer transfer = {.limit = (size_t)max_bytes};
    CURLcode status;
#define SET_OPTION(option, value) \
    do { \
        status = curl_easy_setopt(curl, option, value); \
        if (status != CURLE_OK) \
            goto finish; \
    } while (0)
    SET_OPTION(CURLOPT_URL, url);
    SET_OPTION(CURLOPT_PROTOCOLS_STR, "http,https");
    SET_OPTION(CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
    SET_OPTION(CURLOPT_FOLLOWLOCATION, 1L);
    SET_OPTION(CURLOPT_MAXREDIRS, 5L);
    SET_OPTION(CURLOPT_NOSIGNAL, 1L);
    SET_OPTION(CURLOPT_CONNECTTIMEOUT, 10L);
    SET_OPTION(CURLOPT_TIMEOUT, 30L);
    SET_OPTION(CURLOPT_ACCEPT_ENCODING, "");
    SET_OPTION(CURLOPT_FAILONERROR, 1L);
    SET_OPTION(CURLOPT_WRITEFUNCTION, append_body);
    SET_OPTION(CURLOPT_WRITEDATA, &transfer);
#undef SET_OPTION

    status = curl_easy_perform(curl);
    if (status != CURLE_OK) {
        if (transfer.error != CURLE_OK)
            status = transfer.error;
        goto finish;
    }

    long response;
    status = curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response);
    if (status != CURLE_OK)
        goto finish;
    if (response < 200 || response >= 300 || response == 206) {
        status = CURLE_HTTP_RETURNED_ERROR;
        goto finish;
    }
    if (!transfer.length) {
        status = CURLE_GOT_NOTHING;
        goto finish;
    }

    char *effective;
    status = curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &effective);
    if (status != CURLE_OK)
        goto finish;
    if (!effective || !*effective) {
        status = CURLE_URL_MALFORMAT;
        goto finish;
    }
    const size_t url_length = strlen(effective);
    if (url_length > INT32_MAX) {
        status = CURLE_URL_MALFORMAT;
        goto finish;
    }
    char *owned_url = malloc(url_length + 1);
    if (!owned_url) {
        status = CURLE_OUT_OF_MEMORY;
        goto finish;
    }
    memcpy(owned_url, effective, url_length + 1);
    *result = (mpd_curl_manifest){
        .bytes = transfer.bytes, .length = (int32_t)transfer.length,
        .effective_url = owned_url, .url_length = (int32_t)url_length
    };
    transfer.bytes = NULL;

finish:
    curl_easy_cleanup(curl);
    free(transfer.bytes);
    return status;
}

void mpd_curl_release_manifest(mpd_curl_manifest *manifest)
{
    if (!manifest)
        return;
    free(manifest->bytes);
    free(manifest->effective_url);
    *manifest = (mpd_curl_manifest){0};
}

static int32_t open_playlist(void *data, mpd_hls_live_text url, mpd_hls_loaded_playlist *result)
{
    mpd_curl_playlist_context *context = data;
    if (!context)
        return MPD_HLS_INVALID;
    if (!url.bytes || url.length <= 0 || memchr(url.bytes, 0, (size_t)url.length)) {
        context->last_error = CURLE_URL_MALFORMAT;
        return MPD_HLS_REMOTE_LOAD_FAILED;
    }

    char *terminated = malloc((size_t)url.length + 1);
    if (!terminated) {
        context->last_error = CURLE_OUT_OF_MEMORY;
        return MPD_HLS_REMOTE_LOAD_FAILED;
    }
    memcpy(terminated, url.bytes, (size_t)url.length);
    terminated[url.length] = '\0';

    mpd_curl_manifest downloaded;
    context->last_error = mpd_curl_fetch_manifest(terminated, context->max_bytes, &downloaded);
    free(terminated);
    if (context->last_error != CURLE_OK)
        return MPD_HLS_REMOTE_LOAD_FAILED;

    *result = (mpd_hls_loaded_playlist){
        {downloaded.bytes, downloaded.length}, {(const uint8_t *)downloaded.effective_url, downloaded.url_length}
    };
    return 0;
}

static void close_playlist(void *context, const mpd_hls_loaded_playlist *playlist)
{
    (void)context;
    free((void *)playlist->body.bytes);
    free((void *)playlist->effective_url.bytes);
}

mpd_hls_playlist_loader mpd_curl_make_playlist_loader(mpd_curl_playlist_context *context)
{
    return (mpd_hls_playlist_loader){context, open_playlist, close_playlist};
}
