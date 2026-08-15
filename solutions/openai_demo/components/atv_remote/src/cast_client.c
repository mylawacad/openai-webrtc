/* Cast channel client, port 8009.
 *
 * This example code is in the Public Domain (or CC0 licensed, at your option.)
 */

#include "cast_client.h"
#include "cast_proto.h"
#include "atv_tls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cJSON.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/ssl.h"

#define TAG "CAST"

#define CAST_PORT "8009"

#define CAST_CONNECT_MS   5000
#define CAST_HANDSHAKE_MS 10000
#define CAST_READ_MS      1500
#define CAST_SEND_MS      4000

/* How long to keep reading for the reply we asked for. The television answers a
 * GET_STATUS immediately; this only has to cover keepalives arriving first. */
#define CAST_REPLY_MS 6000

/* A MEDIA_STATUS with full metadata measured around 700 bytes, but that was one
 * title with no artwork. An images array, a queue or long customData pushes well
 * past 4K, and a frame that will not fit cannot be resynchronised - it kills the
 * session, deterministically, for that title. 16K on the heap is cheap next to
 * never being able to confirm a particular show. */
#define CAST_RX_CAP 16384
#define CAST_TX_CAP 512

struct cast_s {
    atv_tls_t tls;
    char      transport[80]; /* UUID of the running app, changes per launch */
    int       media_session_id;
    int       request_id;
    size_t    rx_len;
    uint8_t   rx[CAST_RX_CAP];
};

const char *cast_state_name(cast_state_t state)
{
    switch (state) {
        case CAST_STATE_IDLE:      return "idle";
        case CAST_STATE_BUFFERING: return "buffering";
        case CAST_STATE_PLAYING:   return "playing";
        case CAST_STATE_PAUSED:    return "paused";
        default:                   return "unknown";
    }
}

static esp_err_t send_json(cast_handle_t h, const char *dest, const char *ns,
                           const char *payload)
{
    uint8_t frame[CAST_TX_CAP];
    int     n = cast_enc(frame, sizeof(frame), CAST_SENDER_ID, dest, ns, payload);
    if (n < 0) {
        ESP_LOGE(TAG, "message too long for the send buffer");
        return ESP_ERR_INVALID_SIZE;
    }

    size_t sent = 0;
    while (sent < (size_t)n) {
        int w = atv_tls_write(&h->tls, frame + sent, (size_t)n - sent);
        if (w == MBEDTLS_ERR_SSL_WANT_WRITE || w == MBEDTLS_ERR_SSL_WANT_READ) {
            /* Yield: this runs at priority 5 on core 0, and spinning there
             * starves the idle task and trips the watchdog */
            vTaskDelay(1);
            continue;
        }
        if (w <= 0) {
            ESP_LOGW(TAG, "write failed -0x%04x", (unsigned)-w);
            return ESP_FAIL;
        }
        sent += (size_t)w;
    }
    return ESP_OK;
}

/* Reads frames until one arrives on `ns` whose "type" is `want`, answering
 * keepalives on the way. `out` receives the parsed JSON and belongs to the
 * caller. Returns ESP_ERR_TIMEOUT if the reply does not arrive in time, which
 * is different from the link dying. */
static esp_err_t pump(cast_handle_t h, const char *ns, const char *want, cJSON **out)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)CAST_REPLY_MS * 1000;
    *out = NULL;

    while (esp_timer_get_time() < deadline) {
        const uint8_t *body;
        size_t         body_len, frame_len;

        int split = cast_frame_split(h->rx, h->rx_len, &body, &body_len, &frame_len);
        if (split < 0) {
            ESP_LOGE(TAG, "malformed frame from the television");
            return ESP_FAIL;
        }
        if (split == 0) {
            if (h->rx_len == sizeof(h->rx)) {
                /* A frame we can never complete; dropping bytes here would
                 * desynchronise the stream, so the session has to go. */
                ESP_LOGE(TAG, "frame larger than the receive buffer");
                return ESP_FAIL;
            }
            int r = atv_tls_read(&h->tls, h->rx + h->rx_len, sizeof(h->rx) - h->rx_len);
            if (r == MBEDTLS_ERR_SSL_TIMEOUT || r == MBEDTLS_ERR_SSL_WANT_READ ||
                r == MBEDTLS_ERR_SSL_WANT_WRITE) {
                vTaskDelay(1);
                continue;
            }
            if (r <= 0) {
                ESP_LOGW(TAG, "read failed -0x%04x", (unsigned)-r);
                return ESP_FAIL;
            }
            h->rx_len += (size_t)r;
            continue;
        }

        char  got_ns[80];
        char *payload = (char *)malloc(body_len + 1);
        if (payload == NULL) {
            return ESP_ERR_NO_MEM;
        }
        int decoded = cast_decode(body, body_len, got_ns, sizeof(got_ns),
                                  payload, body_len + 1);

        /* Consume before acting, so an early return cannot leave a frame that
         * the next call would parse again. */
        memmove(h->rx, h->rx + frame_len, h->rx_len - frame_len);
        h->rx_len -= frame_len;

        if (decoded != 0) {
            /* A namespace longer than got_ns, or a field we cannot represent.
             * Not fatal - skip it and keep reading. */
            free(payload);
            continue;
        }

        cJSON *obj = cJSON_Parse(payload);
        free(payload);
        if (obj == NULL) {
            continue;
        }
        const cJSON *type = cJSON_GetObjectItemCaseSensitive(obj, "type");
        const char  *kind = cJSON_IsString(type) ? type->valuestring : "";

        if (strcmp(kind, "PING") == 0) {
            cJSON_Delete(obj);
            if (send_json(h, CAST_PLATFORM_ID, CAST_NS_HEARTBEAT,
                          "{\"type\":\"PONG\"}") != ESP_OK) {
                return ESP_FAIL;
            }
            continue;
        }
        if (strcmp(kind, "CLOSE") == 0) {
            cJSON_Delete(obj);
            ESP_LOGI(TAG, "television closed the channel");
            return ESP_FAIL;
        }
        if (strcmp(got_ns, ns) == 0 && strcmp(kind, want) == 0) {
            *out = obj;
            return ESP_OK;
        }
        cJSON_Delete(obj);
    }
    ESP_LOGW(TAG, "no %s arrived in time", want);
    return ESP_ERR_TIMEOUT;
}

esp_err_t cast_open(const char *host, cast_handle_t *out)
{
    if (host == NULL || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    cast_handle_t h = (cast_handle_t)calloc(1, sizeof(struct cast_s));
    if (h == NULL) {
        return ESP_ERR_NO_MEM;
    }
    h->media_session_id = -1;

    /* No client certificate: this channel takes none */
    atv_tls_cfg_t cfg = {
        .host         = host,
        .port         = CAST_PORT,
        .cert_pem     = NULL,
        .key_pem      = NULL,
        .connect_ms   = CAST_CONNECT_MS,
        .handshake_ms = CAST_HANDSHAKE_MS,
        .read_ms      = CAST_READ_MS,
        .send_ms      = CAST_SEND_MS,
    };
    esp_err_t err = atv_tls_connect(&h->tls, &cfg);
    if (err != ESP_OK) {
        free(h);
        return err;
    }

    err = send_json(h, CAST_PLATFORM_ID, CAST_NS_CONNECTION, "{\"type\":\"CONNECT\"}");
    if (err != ESP_OK) {
        atv_tls_free(&h->tls);
        free(h);
        return err;
    }

    *out = h;
    return ESP_OK;
}

void cast_close(cast_handle_t h)
{
    if (h == NULL) {
        return;
    }
    /* Best effort: the television reclaims the session anyway, and a failed
     * write here must not stop the teardown. */
    send_json(h, CAST_PLATFORM_ID, CAST_NS_CONNECTION, "{\"type\":\"CLOSE\"}");
    atv_tls_free(&h->tls);
    free(h);
}

static cast_state_t state_of(const char *s)
{
    if (s == NULL)                     return CAST_STATE_UNKNOWN;
    if (strcmp(s, "PLAYING") == 0)     return CAST_STATE_PLAYING;
    if (strcmp(s, "PAUSED") == 0)      return CAST_STATE_PAUSED;
    if (strcmp(s, "BUFFERING") == 0)   return CAST_STATE_BUFFERING;
    if (strcmp(s, "IDLE") == 0)        return CAST_STATE_IDLE;
    return CAST_STATE_UNKNOWN;
}

static void copy_str(char *dst, size_t cap, const cJSON *item)
{
    if (cJSON_IsString(item) && item->valuestring != NULL) {
        snprintf(dst, cap, "%s", item->valuestring);
    }
}

/* Asks the platform which app is in front, and connects to it. */
static esp_err_t refresh_app(cast_handle_t h, cast_status_t *out)
{
    char req[80];
    snprintf(req, sizeof(req), "{\"type\":\"GET_STATUS\",\"requestId\":%d}",
             ++h->request_id);

    esp_err_t err = send_json(h, CAST_PLATFORM_ID, CAST_NS_RECEIVER, req);
    if (err != ESP_OK) {
        return err;
    }

    cJSON *reply = NULL;
    err = pump(h, CAST_NS_RECEIVER, "RECEIVER_STATUS", &reply);
    if (err != ESP_OK) {
        return err;
    }

    h->transport[0] = '\0';

    const cJSON *status = cJSON_GetObjectItemCaseSensitive(reply, "status");
    const cJSON *apps   = cJSON_GetObjectItemCaseSensitive(status, "applications");
    const cJSON *app    = cJSON_IsArray(apps) ? cJSON_GetArrayItem(apps, 0) : NULL;
    if (app == NULL) {
        /* Launcher, screensaver or standby: a real answer, not a failure */
        cJSON_Delete(reply);
        return ESP_OK;
    }

    copy_str(out->app, sizeof(out->app),
             cJSON_GetObjectItemCaseSensitive(app, "displayName"));

    /* Only apps that publish a media session can be asked what is playing */
    bool         has_media_ns = false;
    const cJSON *namespaces   = cJSON_GetObjectItemCaseSensitive(app, "namespaces");
    const cJSON *ns_item      = NULL;
    cJSON_ArrayForEach(ns_item, namespaces) {
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(ns_item, "name");
        if (cJSON_IsString(name) && strcmp(name->valuestring, CAST_NS_MEDIA) == 0) {
            has_media_ns = true;
            break;
        }
    }

    const cJSON *transport = cJSON_GetObjectItemCaseSensitive(app, "transportId");
    if (has_media_ns && cJSON_IsString(transport)) {
        snprintf(h->transport, sizeof(h->transport), "%s", transport->valuestring);
    }
    cJSON_Delete(reply);

    if (h->transport[0] == '\0') {
        return ESP_OK;
    }
    return send_json(h, h->transport, CAST_NS_CONNECTION, "{\"type\":\"CONNECT\"}");
}

esp_err_t cast_get_status(cast_handle_t h, cast_status_t *out)
{
    if (h == NULL || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->position_s = -1;
    out->duration_s = -1;
    out->session_id = -1;

    /* Re-read every time: the transport id changes whenever the app is
     * relaunched, and a stale one is silently ignored by the television. */
    h->media_session_id = -1;
    esp_err_t err = refresh_app(h, out);
    if (err != ESP_OK) {
        return err;
    }
    if (h->transport[0] == '\0') {
        return ESP_OK; /* nothing in front that can be asked */
    }

    char req[80];
    snprintf(req, sizeof(req), "{\"type\":\"GET_STATUS\",\"requestId\":%d}",
             ++h->request_id);
    err = send_json(h, h->transport, CAST_NS_MEDIA, req);
    if (err != ESP_OK) {
        return err;
    }

    cJSON *reply = NULL;
    err = pump(h, CAST_NS_MEDIA, "MEDIA_STATUS", &reply);
    if (err != ESP_OK) {
        return err;
    }

    const cJSON *list = cJSON_GetObjectItemCaseSensitive(reply, "status");
    const cJSON *st   = cJSON_IsArray(list) ? cJSON_GetArrayItem(list, 0) : NULL;
    if (st == NULL) {
        /* App open, nothing loaded. This is exactly what a details page looks
         * like, so it must read as a clean answer rather than an error. */
        cJSON_Delete(reply);
        return ESP_OK;
    }

    out->has_media = true;

    const cJSON *player = cJSON_GetObjectItemCaseSensitive(st, "playerState");
    out->state = state_of(cJSON_IsString(player) ? player->valuestring : NULL);

    const cJSON *pos = cJSON_GetObjectItemCaseSensitive(st, "currentTime");
    if (cJSON_IsNumber(pos)) {
        out->position_s = (int)pos->valuedouble;
    }
    const cJSON *session = cJSON_GetObjectItemCaseSensitive(st, "mediaSessionId");
    if (cJSON_IsNumber(session)) {
        h->media_session_id = session->valueint;
        out->session_id     = session->valueint;
    }
    const cJSON *cmds = cJSON_GetObjectItemCaseSensitive(st, "supportedMediaCommands");
    if (cJSON_IsNumber(cmds)) {
        out->can_pause = ((unsigned)cmds->valueint & 1u) != 0; /* bit 0 = PAUSE */
    }

    const cJSON *media = cJSON_GetObjectItemCaseSensitive(st, "media");
    if (media != NULL) {
        const cJSON *dur = cJSON_GetObjectItemCaseSensitive(media, "duration");
        if (cJSON_IsNumber(dur)) {
            out->duration_s = (int)dur->valuedouble;
        }
        const cJSON *meta = cJSON_GetObjectItemCaseSensitive(media, "metadata");
        if (meta != NULL) {
            copy_str(out->title, sizeof(out->title),
                     cJSON_GetObjectItemCaseSensitive(meta, "title"));
            copy_str(out->subtitle, sizeof(out->subtitle),
                     cJSON_GetObjectItemCaseSensitive(meta, "subtitle"));
        }
    }

    cJSON_Delete(reply);
    return ESP_OK;
}

static esp_err_t media_cmd(cast_handle_t h, const char *type)
{
    if (h == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (h->transport[0] == '\0' || h->media_session_id < 0) {
        /* cast_get_status() supplies both, and without them the television
         * silently drops the command rather than reporting anything. */
        return ESP_ERR_INVALID_STATE;
    }

    char req[128];
    snprintf(req, sizeof(req),
             "{\"type\":\"%s\",\"mediaSessionId\":%d,\"requestId\":%d}",
             type, h->media_session_id, ++h->request_id);

    esp_err_t err = send_json(h, h->transport, CAST_NS_MEDIA, req);
    if (err != ESP_OK) {
        return err;
    }

    /* The reply is a MEDIA_STATUS carrying the new state, so a command that was
     * accepted is distinguishable from one that was ignored. */
    cJSON *reply = NULL;
    err = pump(h, CAST_NS_MEDIA, "MEDIA_STATUS", &reply);
    if (err == ESP_OK) {
        cJSON_Delete(reply);
    }
    return err;
}

esp_err_t cast_pause(cast_handle_t h)
{
    return media_cmd(h, "PAUSE");
}

esp_err_t cast_resume(cast_handle_t h)
{
    return media_cmd(h, "PLAY");
}
