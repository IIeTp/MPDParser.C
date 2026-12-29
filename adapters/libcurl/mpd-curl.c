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

typedef struct curl_playlist_slot {
    CURL *easy;
    manifest_transfer transfer;
    mpd_curl_manifest manifest;
    CURLcode status;
    bool ready;
    char *origin;
    struct curl_playlist_slot *next, *waiting_for;
    bool connected;
} curl_playlist_slot;

typedef struct {
    CURLM *multi;
    curl_playlist_slot *connecting;
    size_t references;
    size_t limit;
    bool multiplex, failed, completed;
} curl_transport;

struct mpd_curl_async_context {
    curl_transport *transport;
    curl_playlist_slot slots[MPD_HLS_REMOTE_PARALLEL + 1];
};

static int on_connected(void *data, char *remote, char *local, int port, int local_port)
{
    (void)remote;
    (void)local;
    (void)port;
    (void)local_port;
    curl_playlist_slot *slot = data;
    slot->connected = true;
    return CURL_PREREQFUNC_OK;
}

// Wait only for TLS negotiation. With PIPEWAIT some libcurl versions wait
// for the entire first HTTP/1.1 response, which can be a blocking HLS reload.
// Add handles outside the libcurl callback. A failed or cancelled handshake
// must also release its waiters before the slot can be reused.
static void dispatch_waiters(curl_transport *transport)
{
    curl_playlist_slot **link = &transport->connecting;
    while (*link) {
        curl_playlist_slot *slot = *link;
        if (!slot->connected) {
            if (!slot->waiting_for || !slot->waiting_for->connected) {
                link = &slot->next;
                continue;
            }
            if (curl_multi_add_handle(transport->multi, slot->easy) != CURLM_OK) {
                curl_easy_cleanup(slot->easy);
                slot->easy = NULL;
                slot->status = CURLE_FAILED_INIT;
                slot->ready = true;
                transport->completed = true;
            }
            slot->waiting_for = NULL;
        }
        *link = slot->next;
        slot->next = NULL;
        free(slot->origin);
        slot->origin = NULL;
    }
}

static void release_easy(curl_transport *transport, curl_playlist_slot *slot)
{
    if (slot->easy) {
        if (!slot->waiting_for)
            curl_multi_remove_handle(transport->multi, slot->easy);
        if (slot->origin || slot->waiting_for) {
            slot->connected = true;
            dispatch_waiters(transport);
        }
        curl_easy_cleanup(slot->easy);
        slot->easy = NULL;
    }
}

// CURLOPT_URL already copied the complete URL. Use its authority only as a
// scheduling hint. libcurl decides whether a connection can actually be reused.
static bool enqueue(curl_transport *transport, curl_playlist_slot *slot, CURL *easy, char *url)
{
    if (!transport->multiplex || !curl_strnequal(url, "https://", 8))
        return curl_multi_add_handle(transport->multi, easy) == CURLM_OK;

    url[8 + strcspn(url + 8, "/?#")] = 0;
    curl_playlist_slot **tail = &transport->connecting;
    while (*tail) {
        curl_playlist_slot *peer = *tail;
        if (peer->origin && curl_strequal(peer->origin, url))
            slot->waiting_for = peer;
        tail = &peer->next;
    }
    if (!slot->waiting_for) {
        if (curl_easy_setopt(easy, CURLOPT_PREREQFUNCTION, on_connected) != CURLE_OK ||
            curl_easy_setopt(easy, CURLOPT_PREREQDATA, (void *)slot) != CURLE_OK ||
            curl_multi_add_handle(transport->multi, easy) != CURLM_OK)
            return false;
        slot->origin = url;
    }
    *tail = slot;
    return true;
}

static int32_t start_async(void *data, int32_t number, mpd_hls_live_text url)
{
    mpd_curl_async_context *context = data;
    if (!context || (uint32_t)number > MPD_HLS_REMOTE_PARALLEL)
        return MPD_HLS_INVALID;
    curl_playlist_slot *slot = context->slots + number;
    curl_transport *transport = context->transport;
    if (transport->failed || slot->easy || slot->ready)
        return MPD_HLS_REMOTE_LOAD_FAILED;
    char *terminated;
    if (copy_url(url, &terminated) != CURLE_OK)
        return MPD_HLS_REMOTE_LOAD_FAILED;
    CURL *easy = curl_easy_init();
    slot->transfer.limit = transport->limit;
    if (!easy || configure_transfer(easy, terminated, &slot->transfer) != CURLE_OK ||
        curl_easy_setopt(easy, CURLOPT_PRIVATE, (void *)slot) != CURLE_OK ||
        !enqueue(transport, slot, easy, terminated)) {
        if (easy)
            curl_easy_cleanup(easy);
        free(terminated);
        return MPD_HLS_REMOTE_LOAD_FAILED;
    }
    if (!slot->origin)
        free(terminated);
    slot->easy = easy;
    return 0;
}

static void complete_async(curl_transport *transport, CURLMsg *message)
{
    if (message->msg != CURLMSG_DONE)
        return;
    // Polling one operation can finish a transfer belonging to another.
    char *owner = NULL;
    if (curl_easy_getinfo(message->easy_handle, CURLINFO_PRIVATE, &owner) != CURLE_OK || !owner) {
        transport->failed = true;
        return;
    }
    curl_playlist_slot *slot = (void *)owner;
    slot->status = finish_transfer(slot->easy, message->data.result, &slot->transfer, &slot->manifest);
    release_easy(transport, slot);
    free(slot->transfer.bytes);
    slot->transfer.bytes = NULL;
    slot->ready = true;
    if (transport->references > 1)
        transport->completed = true;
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
        curl_transport *transport = context->transport;
        if (transport->failed || curl_multi_perform(transport->multi, &running) != CURLM_OK) {
            transport->failed = true;
            return MPD_HLS_REMOTE_LOAD_FAILED;
        }
        dispatch_waiters(transport);
        int remaining;
        CURLMsg *message;
        while ((message = curl_multi_info_read(transport->multi, &remaining)) != NULL)
            complete_async(transport, message);
        if (transport->failed)
            return MPD_HLS_REMOTE_LOAD_FAILED;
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
    release_easy(context->transport, slot);
    free(slot->transfer.bytes);
    mpd_curl_release_manifest(&slot->manifest);
    *slot = (curl_playlist_slot){0};
}

static mpd_curl_async_context *new_context(curl_transport *transport)
{
    if (transport->failed || transport->references == SIZE_MAX)
        return NULL;
    mpd_curl_async_context *context = calloc(1, sizeof *context);
    if (context) {
        context->transport = transport;
        ++transport->references;
    }
    return context;
}

mpd_curl_async_context *mpd_curl_async_create(int32_t max_bytes)
{
    if (max_bytes <= 0)
        return NULL;
    curl_transport *transport = calloc(1, sizeof *transport);
    if (!transport)
        return NULL;
    transport->limit = (size_t)max_bytes;
    transport->multi = curl_multi_init();
    mpd_curl_async_context *context = transport->multi ? new_context(transport) : NULL;
    if (!context) {
        if (transport->multi)
            curl_multi_cleanup(transport->multi);
        free(transport);
    }
    return context;
}

mpd_curl_async_context *mpd_curl_async_create_multiplexed(int32_t max_bytes)
{
    mpd_curl_async_context *context = mpd_curl_async_create(max_bytes);
    if (context)
        context->transport->multiplex = (curl_version_info(CURLVERSION_NOW)->features & CURL_VERSION_HTTP2) != 0;
    return context;
}

mpd_curl_async_context *mpd_curl_async_share(mpd_curl_async_context *peer)
{
    return peer ? new_context(peer->transport) : NULL;
}

mpd_hls_async_loader mpd_curl_make_async_loader(mpd_curl_async_context *context)
{
    return (mpd_hls_async_loader){context, start_async, poll_async, close_async};
}

CURLMcode mpd_curl_async_wait(mpd_curl_async_context *context, int32_t timeout_ms)
{
    if (!context || timeout_ms < 0)
        return CURLM_BAD_FUNCTION_ARGUMENT;
    curl_transport *transport = context->transport;
    // A peer polled earlier in this turn may already have a result waiting.
    if (transport->completed) {
        transport->completed = false;
        return CURLM_OK;
    }
    return curl_multi_poll(transport->multi, NULL, 0, timeout_ms, NULL);
}

void mpd_curl_async_destroy(mpd_curl_async_context *context)
{
    if (!context)
        return;
    for (int32_t i = 0; i <= MPD_HLS_REMOTE_PARALLEL; ++i)
        close_async(context, i);
    curl_transport *transport = context->transport;
    if (--transport->references == 0) {
        curl_multi_cleanup(transport->multi);
        free(transport);
    }
    free(context);
}
