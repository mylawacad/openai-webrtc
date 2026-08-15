#include "atv_remote.h"

#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>

#include "atv_tls.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"


#define TAG "ATV"

#define RX_BUF_SZ      2048
#define TX_BUF_SZ      1024
#define HANDSHAKE_MS   10000
#define SELECT_TICK_MS 500

/* Bounds on how long the session task can sit inside a blocking mbedTLS call.
 * READ_TO_MS is enforced at the mbedTLS layer (conf_read_timeout + the
 * f_recv_timeout bio); SEND_TO_MS is SO_SNDTIMEO on the socket.
 *
 * Sized for what the traffic actually is -- frames here are at most ~420 bytes
 * to a peer on the same LAN -- not for a generous-looking round number. Every
 * millisecond of these lands in JOIN_WAIT_MS below, and atv_close() sits on the
 * hot path: session_up() calls it before each reconnect and the CMD_KEY refusal
 * calls it before answering the child. */
#define READ_TO_MS 2000
/* Generous, because tx() treats any write failure as fatal: a partial write
 * desynchronises the TV's varint framer permanently, so there is no retry. The
 * launch frame goes out while the TV is rendering its launcher, when its socket
 * is least likely to be drained promptly. */
#define SEND_TO_MS 4000

/* Bound on the whole handshake. mbedtls_ssl_handshake() returns
 * MBEDTLS_ERR_SSL_TIMEOUT after each READ_TO_MS of peer silence, so retrying
 * needs a deadline: a TV that accepts TCP and then goes quiet would otherwise
 * hold the worker forever. */
#define TLS_HANDSHAKE_MS 15000

/* Bound on the TCP connect. mbedtls_net_connect() blocks with no timeout, and
 * CONFIG_LWIP_TCP_SYNMAXRTX=12 against a backoff table that left-shifts the RTO
 * means a powered-off TV would hold the worker for minutes. */
#define CONNECT_TO_MS 5000

/* Must outlast one worst-case task iteration, or destroy() takes the
 * deliberate-leak path on a task that was about to exit anyway - costing a
 * socket and ~21 KB each time, against CONFIG_LWIP_MAX_SOCKETS=10. */
#define JOIN_WAIT_MS 8000

/* Omits one term: waiting for ssl_lock, which another thread could hold for up
 * to SEND_TO_MS. That term is zero today because tv_ctl's worker is the sole
 * caller of BOTH atv_close() and atv_launch()/atv_key(), so it can never be
 * inside tx() while it is also tearing the session down. If a second caller
 * ever appears, add another SEND_TO_MS here and raise JOIN_WAIT_MS to match.
 * Note also that an assert can only constrain the constants -- it cannot check
 * the runtime premises (mbedTLS honouring conf_read_timeout, lwIP honouring
 * SO_SNDTIMEO, the socket actually being blocking). */
_Static_assert(SELECT_TICK_MS + READ_TO_MS + SEND_TO_MS < JOIN_WAIT_MS,
               "join must outlast one worst-case session-task iteration");

#define BIT_TASK_EXITED BIT0

struct atv_handle_s {
    atv_tls_t tls;

    /* One lock for the whole ssl context, not just writers. The RECEIVE path
     * also emits records -- mbedtls_ssl_read sends alerts (e.g. no_renegotiation
     * on an inbound HelloRequest, or a fatal alert on a bad record), and those
     * mutate ssl->out_msg and bump out_ctr, exactly the state ssl_write owns.
     * MBEDTLS_THREADING_C is off in this project, so mbedTLS adds no locking of
     * its own and a concurrent read+write corrupts the TLS sequence number. */
    SemaphoreHandle_t  ssl_lock;
    EventGroupHandle_t events;

    volatile bool running;
    volatile bool ready;
    volatile bool is_on;
    volatile bool tls_up;
    volatile bool task_started;

    uint8_t rx[RX_BUF_SZ];
    size_t  rx_len;
};

/* ---- transport ---- */

/* A partial write desynchronises the TV's varint framer for the rest of the
 * connection, so a short write kills the session rather than limping on. */
static esp_err_t tx(atv_handle_t h, const uint8_t *buf, size_t len)
{
    if (!h->tls_up) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(h->ssl_lock, portMAX_DELAY);

    esp_err_t err = ESP_OK;
    size_t    sent = 0;
    while (sent < len) {
        int w = atv_tls_write(&h->tls, buf + sent, len - sent);
        if (w == MBEDTLS_ERR_SSL_WANT_READ || w == MBEDTLS_ERR_SSL_WANT_WRITE) {
            /* Not reachable on a blocking socket, but never spin a priority-5
             * task on core 0 without yielding -- that starves the idle task and
             * trips the watchdog. */
            vTaskDelay(1);
            continue;
        }
        if (w <= 0) {
            ESP_LOGE(TAG, "write failed (-0x%04x) after %u/%u bytes; session is "
                          "now desynchronised, dropping it",
                     (unsigned)-w, (unsigned)sent, (unsigned)len);
            h->ready  = false;
            h->tls_up = false;
            err = ESP_FAIL;
            break;
        }
        sent += (size_t)w;
    }

    xSemaphoreGive(h->ssl_lock);
    return err;
}

/* ---- inbound ---- */

static void handle_message(atv_handle_t h, const uint8_t *body, size_t len)
{
    atv_msg_type_t type;
    uint32_t       val;
    uint8_t        out[256];
    int            n;

    if (atv_decode(body, len, &type, &val) != 0) {
        ESP_LOGW(TAG, "undecodable message (%u bytes), ignored", (unsigned)len);
        return;
    }

    switch (type) {
        case ATV_MSG_CONFIGURE:
            n = atv_enc_configure(out, sizeof(out), "atvremote", "1.0.0");
            if (n > 0 && tx(h, out, (size_t)n) == ESP_OK) {
                ESP_LOGI(TAG, "handshake: configure echoed");
            }
            break;

        case ATV_MSG_SET_ACTIVE:
            n = atv_enc_set_active(out, sizeof(out));
            /* Only claim readiness if our reply actually went out. */
            if (n > 0 && tx(h, out, (size_t)n) == ESP_OK) {
                h->ready = true;
                ESP_LOGI(TAG, "handshake: session live");
            } else {
                ESP_LOGE(TAG, "handshake: failed to send set_active");
            }
            break;

        case ATV_MSG_PING_REQ:
            /* Unanswered pings get the session dropped mid-recipe. */
            n = atv_enc_ping_response(out, sizeof(out), val);
            if (n > 0) {
                tx(h, out, (size_t)n);
            }
            break;

        case ATV_MSG_START:
            h->is_on = (val != 0);
            ESP_LOGI(TAG, "TV reports is_on=%d", (int)h->is_on);
            break;

        case ATV_MSG_ERROR:
            ESP_LOGW(TAG, "TV reported remote_error");
            break;

        default:
            break;
    }
}

/* Returns false when the stream cannot be resynchronised.
 * Must be called WITHOUT ssl_lock held: handle_message -> tx takes it. */
static bool drain_frames(atv_handle_t h)
{
    for (;;) {
        /* Without this a burst of frames costs one tx() each - up to SEND_TO_MS
         * apiece on a stalled socket - before `running` is rechecked, making
         * teardown unbounded. Leftover bytes go with the session. */
        if (!h->running) {
            return true;
        }
        const uint8_t *body;
        size_t         body_len, frame_len;
        int r = atv_frame_split(h->rx, h->rx_len, &body, &body_len, &frame_len);

        if (r < 0) {
            ESP_LOGE(TAG, "malformed length prefix; cannot resynchronise");
            return false;
        }
        if (r == 0) {
            /* A full buffer with no complete frame means the declared frame is
             * bigger than RX_BUF_SZ and can never complete, and there is no way
             * to skip it without knowing where it ends. */
            if (h->rx_len >= RX_BUF_SZ) {
                ESP_LOGE(TAG, "inbound frame exceeds %d byte buffer; dropping session",
                         RX_BUF_SZ);
                return false;
            }
            return true;
        }
        handle_message(h, body, body_len);
        memmove(h->rx, h->rx + frame_len, h->rx_len - frame_len);
        h->rx_len -= frame_len;
    }
}

/* ---- session task ----
 * Owns the socket. Recipe steps are issued from the caller's thread; this task
 * exists so pings keep being answered during the long waits between them.
 */
static void atv_task(void *arg)
{
    atv_handle_t       h  = (atv_handle_t)arg;
    EventGroupHandle_t eg = h->events; /* copy: h may be freed once we signal */

    while (h->running) {
        xSemaphoreTake(h->ssl_lock, portMAX_DELAY);
        bool have_buffered = mbedtls_ssl_get_bytes_avail(&h->tls.ssl) > 0;
        xSemaphoreGive(h->ssl_lock);

        if (!have_buffered) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(h->tls.net.fd, &rfds);
            struct timeval to = {
                .tv_sec  = SELECT_TICK_MS / 1000,
                .tv_usec = (SELECT_TICK_MS % 1000) * 1000,
            };
            int s = select(h->tls.net.fd + 1, &rfds, NULL, NULL, &to);
            if (s < 0) {
                ESP_LOGE(TAG, "select failed");
                break;
            }
            if (s == 0) {
                continue; /* idle tick -- also how we notice running == false */
            }
        }

        xSemaphoreTake(h->ssl_lock, portMAX_DELAY);
        int r = atv_tls_read(&h->tls, h->rx + h->rx_len, RX_BUF_SZ - h->rx_len);
        xSemaphoreGive(h->ssl_lock);

        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE ||
            r == MBEDTLS_ERR_SSL_TIMEOUT) {
            /* SSL_TIMEOUT is reachable because f_recv_timeout is wired up and
             * mbedtls_ssl_conf_read_timeout() is set -- a record that straddles
             * TCP segments is retried, not treated as a dead connection. */
            continue;
        }
        if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
            ESP_LOGI(TAG, "peer closed the connection");
            break;
        }
        if (r <= 0) {
            ESP_LOGW(TAG, "read failed (-0x%04x)", (unsigned)-r);
            break;
        }
        h->rx_len += (size_t)r;
        if (!drain_frames(h)) {
            break;
        }
    }

    h->ready   = false;
    h->tls_up  = false;
    h->running = false;

    /* Nothing may touch h after this point. */
    xEventGroupSetBits(eg, BIT_TASK_EXITED);
    vTaskDelete(NULL);
}

/* ---- teardown shared by the failure paths and atv_close ---- */

static void destroy(atv_handle_t h)
{
    if (h == NULL) {
        return;
    }
    /* Only if a task was actually started: a handle torn down before
     * xTaskCreate can never receive BIT_TASK_EXITED. */
    if (h->task_started) {
        h->running = false;
        EventBits_t bits = xEventGroupWaitBits(h->events, BIT_TASK_EXITED,
                                               pdTRUE, pdFALSE,
                                               pdMS_TO_TICKS(JOIN_WAIT_MS));
        if ((bits & BIT_TASK_EXITED) == 0) {
            /* One of the bounds above was not honoured. Leak rather than free
             * memory a live task may still be reading: a leak is recoverable,
             * a use-after-free is not. */
            ESP_LOGE(TAG, "session task did not exit in %d ms; leaking handle "
                          "instead of freeing it under a live task", JOIN_WAIT_MS);
            return;
        }
    }

    atv_tls_free(&h->tls);

    if (h->ssl_lock) {
        vSemaphoreDelete(h->ssl_lock);
    }
    if (h->events) {
        vEventGroupDelete(h->events);
    }
    free(h);
}

/* ---- public ---- */

esp_err_t atv_open(const atv_cfg_t *cfg, atv_handle_t *out)
{
    if (cfg == NULL || out == NULL || cfg->host == NULL ||
        cfg->cert_pem == NULL || cfg->key_pem == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    atv_handle_t h = calloc(1, sizeof(*h));
    if (h == NULL) {
        return ESP_ERR_NO_MEM;
    }

    h->ssl_lock = xSemaphoreCreateMutex();
    h->events   = xEventGroupCreate();
    if (h->ssl_lock == NULL || h->events == NULL) {
        destroy(h);
        return ESP_ERR_NO_MEM;
    }

    atv_tls_cfg_t tls_cfg = {
        .host = cfg->host, .port = "6466",
        .cert_pem = cfg->cert_pem, .key_pem = cfg->key_pem,
        .connect_ms = CONNECT_TO_MS, .handshake_ms = TLS_HANDSHAKE_MS,
        .read_ms = READ_TO_MS, .send_ms = SEND_TO_MS,
    };
    esp_err_t terr = atv_tls_connect(&h->tls, &tls_cfg);
    if (terr != ESP_OK) {
        destroy(h);
        /* ESP_ERR_INVALID_STATE from here means the TV rejected our certificate,
         * which is how "not paired" arrives. Passed straight through so the
         * caller can tell it apart from a television that is switched off. */
        return terr;
    }
    h->tls_up = true;

    h->running = true;
    /* Core 0 / priority 5 matches the "blocking work" rule in CLAUDE.md. This is
     * a component, so it cannot use the app's named thread scheduler -- the stack
     * size lives here, not in thread_scheduler() in main.c. */
    if (xTaskCreatePinnedToCore(atv_task, "atv_sess", 5120, h, 5, NULL, 0) != pdPASS) {
        h->running = false;
        destroy(h);
        return ESP_ERR_NO_MEM;
    }
    h->task_started = true;

    /* The TV opens the protocol handshake by sending configure. */
    int waited = 0;
    while (!h->ready && waited < HANDSHAKE_MS && h->running) {
        vTaskDelay(pdMS_TO_TICKS(100));
        waited += 100;
    }
    if (!h->ready) {
        ESP_LOGE(TAG, "protocol handshake timed out after %d ms", waited);
        destroy(h);
        return ESP_ERR_TIMEOUT;
    }

    ESP_LOGI(TAG, "handshake done in %d ms, warming up %d ms", waited, ATV_WARMUP_MS);
    vTaskDelay(pdMS_TO_TICKS(ATV_WARMUP_MS));

    *out = h;
    return ESP_OK;
}

void atv_close(atv_handle_t h)
{
    destroy(h);
}

bool atv_is_ready(atv_handle_t h) { return h && h->ready && h->running && h->tls_up; }
bool atv_is_on(atv_handle_t h)    { return h && h->is_on; }

esp_err_t atv_launch(atv_handle_t h, const char *app_link)
{
    if (!atv_is_ready(h) || app_link == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t buf[TX_BUF_SZ];
    int n = atv_enc_launch(buf, sizeof(buf), app_link);
    if (n < 0) {
        return ESP_ERR_INVALID_SIZE;
    }
    ESP_LOGI(TAG, "launch %s", app_link);
    return tx(h, buf, (size_t)n);
}

esp_err_t atv_key(atv_handle_t h, uint32_t keycode)
{
    if (!atv_is_ready(h)) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t buf[64];
    int n = atv_enc_key(buf, sizeof(buf), keycode, ATV_DIR_SHORT);
    if (n < 0) {
        return ESP_ERR_INVALID_SIZE;
    }
    ESP_LOGI(TAG, "key %u", (unsigned)keycode);
    return tx(h, buf, (size_t)n);
}
