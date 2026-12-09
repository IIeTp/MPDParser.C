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

static CURLcode configure_transfer(CURL *curl, const char *url, manifest_transfer *transfer)
{
    CURLcode status;
#define SET_OPTION(option, value) \
    do { \
        status = curl_easy_setopt(curl, option, value); \
        if (status != CURLE_OK) \
            return status; \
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
    SET_OPTION(CURLOPT_WRITEDATA, transfer);
#undef SET_OPTION
    return CURLE_OK;
}

static CURLcode finish_transfer(CURL *curl, CURLcode status, manifest_transfer *transfer, mpd_curl_manifest *result)
{
    if (status != CURLE_OK)
        return transfer->error != CURLE_OK ? transfer->error : status;
    long response;
    status = curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response);
    if (status != CURLE_OK)
        return status;
    if (response < 200 || response >= 300 || response == 206)
        return CURLE_HTTP_RETURNED_ERROR;
    if (!transfer->length)
        return CURLE_GOT_NOTHING;

    char *effective;
    status = curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &effective);
    if (status != CURLE_OK)
        return status;
    if (!effective || !*effective)
        return CURLE_URL_MALFORMAT;
    const size_t url_length = strlen(effective);
    if (url_length > INT32_MAX)
        return CURLE_URL_MALFORMAT;
    char *owned_url = malloc(url_length + 1);
    if (!owned_url)
        return CURLE_OUT_OF_MEMORY;
    memcpy(owned_url, effective, url_length + 1);
    *result = (mpd_curl_manifest){
        .bytes = transfer->bytes, .length = (int32_t)transfer->length,
        .effective_url = owned_url, .url_length = (int32_t)url_length
    };
    transfer->bytes = NULL;
    return CURLE_OK;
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
    CURLcode status = configure_transfer(curl, url, &transfer);
    if (status == CURLE_OK)
        status = finish_transfer(curl, curl_easy_perform(curl), &transfer, result);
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

static CURLcode copy_url(mpd_hls_live_text url, char **terminated)
{
    if (!url.bytes || url.length <= 0 || memchr(url.bytes, 0, (size_t)url.length))
        return CURLE_URL_MALFORMAT;
    char *copy = malloc((size_t)url.length + 1);
    if (!copy)
        return CURLE_OUT_OF_MEMORY;
    memcpy(copy, url.bytes, (size_t)url.length);
    copy[url.length] = '\0';
    *terminated = copy;
    return CURLE_OK;
}

static mpd_hls_loaded_playlist playlist_view(const mpd_curl_manifest *manifest)
{
    return (mpd_hls_loaded_playlist){{manifest->bytes, manifest->length},
        {(const uint8_t *)manifest->effective_url, manifest->url_length}};
}

static int32_t open_playlist(void *data, mpd_hls_live_text url, mpd_hls_loaded_playlist *result)
{
    mpd_curl_playlist_context *context = data;
    if (!context)
        return MPD_HLS_INVALID;
    char *terminated;
    context->last_error = copy_url(url, &terminated);
    if (context->last_error != CURLE_OK)
        return MPD_HLS_REMOTE_LOAD_FAILED;

    mpd_curl_manifest downloaded;
    context->last_error = mpd_curl_fetch_manifest(terminated, context->max_bytes, &downloaded);
    free(terminated);
    if (context->last_error != CURLE_OK)
        return MPD_HLS_REMOTE_LOAD_FAILED;

    *result = playlist_view(&downloaded);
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

typedef struct {
    CURL *easy;
    manifest_transfer transfer;
    mpd_curl_manifest manifest;
    CURLcode status;
    bool ready;
} curl_playlist_slot;

struct mpd_curl_async_context {
    CURLM *multi;
    size_t limit;
    curl_playlist_slot slots[MPD_HLS_REMOTE_PARALLEL + 1];
    bool failed;
};

static void release_easy(mpd_curl_async_context *context, curl_playlist_slot *slot)
{
    if (slot->easy) {
        curl_multi_remove_handle(context->multi, slot->easy);
        curl_easy_cleanup(slot->easy);
        slot->easy = NULL;
    }
}

static int32_t start_async(void *data, int32_t number, mpd_hls_live_text url)
{
    mpd_curl_async_context *context = data;
    if (!context || (uint32_t)number > MPD_HLS_REMOTE_PARALLEL)
        return MPD_HLS_INVALID;
    curl_playlist_slot *slot = context->slots + number;
    if (context->failed || slot->easy || slot->ready)
        return MPD_HLS_REMOTE_LOAD_FAILED;
    char *terminated;
    if (copy_url(url, &terminated) != CURLE_OK)
        return MPD_HLS_REMOTE_LOAD_FAILED;
    CURL *easy = curl_easy_init();
    slot->transfer.limit = context->limit;
    const CURLcode configured = easy ? configure_transfer(easy, terminated, &slot->transfer) : CURLE_FAILED_INIT;
    free(terminated);
    if (configured != CURLE_OK || curl_multi_add_handle(context->multi, easy) != CURLM_OK) {
        if (easy)
            curl_easy_cleanup(easy);
        return MPD_HLS_REMOTE_LOAD_FAILED;
    }
    slot->easy = easy;
    return 0;
}

static void complete_async(mpd_curl_async_context *context, CURLMsg *message)
{
    if (message->msg != CURLMSG_DONE)
        return;
    for (int32_t i = 0; i <= MPD_HLS_REMOTE_PARALLEL; ++i) {
        curl_playlist_slot *slot = context->slots + i;
        if (slot->easy != message->easy_handle)
            continue;
        slot->status = finish_transfer(slot->easy, message->data.result, &slot->transfer, &slot->manifest);
        release_easy(context, slot);
        free(slot->transfer.bytes);
        slot->transfer.bytes = NULL;
        slot->ready = true;
        break;
    }
}

static int32_t poll_async(void *data, int32_t number, mpd_hls_loaded_playlist *result)
{
    mpd_curl_async_context *context = data;
    if (!context || !result || (uint32_t)number > MPD_HLS_REMOTE_PARALLEL)
        return MPD_HLS_INVALID;
    curl_playlist_slot *slot = context->slots + number;
    if (!slot->ready) {
        if (!slot->easy)
            return MPD_HLS_INVALID;
        int running;
        if (context->failed || curl_multi_perform(context->multi, &running) != CURLM_OK) {
            context->failed = true;
            return MPD_HLS_REMOTE_LOAD_FAILED;
        }
        int remaining;
        CURLMsg *message;
        while ((message = curl_multi_info_read(context->multi, &remaining)) != NULL)
            complete_async(context, message);
        if (!slot->ready)
            return MPD_HLS_REMOTE_PENDING;
    }
    if (slot->status != CURLE_OK)
        return MPD_HLS_REMOTE_LOAD_FAILED;
    *result = playlist_view(&slot->manifest);
    return 0;
}

static void close_async(void *data, int32_t number)
{
    mpd_curl_async_context *context = data;
    if (!context || (uint32_t)number > MPD_HLS_REMOTE_PARALLEL)
        return;
    curl_playlist_slot *slot = context->slots + number;
    release_easy(context, slot);
    free(slot->transfer.bytes);
    mpd_curl_release_manifest(&slot->manifest);
    *slot = (curl_playlist_slot){0};
}

mpd_curl_async_context *mpd_curl_async_create(int32_t max_bytes)
{
    if (max_bytes <= 0)
        return NULL;
    mpd_curl_async_context *context = calloc(1, sizeof *context);
    if (!context)
        return NULL;
    context->multi = curl_multi_init();
    if (!context->multi) {
        free(context);
        return NULL;
    }
    context->limit = (size_t)max_bytes;
    return context;
}

mpd_hls_async_loader mpd_curl_make_async_loader(mpd_curl_async_context *context)
{
    return (mpd_hls_async_loader){context, start_async, poll_async, close_async};
}

CURLMcode mpd_curl_async_wait(mpd_curl_async_context *context, int32_t timeout_ms)
{
    if (!context || timeout_ms < 0)
        return CURLM_BAD_FUNCTION_ARGUMENT;
    return curl_multi_poll(context->multi, NULL, 0, timeout_ms, NULL);
}

void mpd_curl_async_destroy(mpd_curl_async_context *context)
{
    if (!context)
        return;
    for (int32_t i = 0; i <= MPD_HLS_REMOTE_PARALLEL; ++i)
        close_async(context, i);
    curl_multi_cleanup(context->multi);
    free(context);
}
