#include "atv_pair.h"
#include "atv_polo.h"
#include "atv_proto.h"
#include "atv_tls.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"

#define TAG "ATV_PAIR"

#define PAIR_PORT      "6467"
#define CONNECT_MS     5000
#define HANDSHAKE_MS   15000
#define READ_MS        4000
#define SEND_MS        4000
#define RX_BUF_SZ      1024
/* Overall wait for one polo reply. Longer than READ_MS, which only bounds a
 * single read and fires whenever a record straddles two TCP segments. */
#define PAIR_REPLY_MS  12000
#define RSA_MAX_BYTES  520 /* RSA-4096 modulus, well past the 2048 in use */

struct atv_pair_s {
    atv_tls_t tls;
    /* Taken from the certificates immediately after the handshake: the peer
     * certificate pointer is only valid until a renegotiation. */
    uint8_t client_n[RSA_MAX_BYTES]; size_t client_n_len;
    uint8_t client_e[RSA_MAX_BYTES]; size_t client_e_len;
    uint8_t server_n[RSA_MAX_BYTES]; size_t server_n_len;
    uint8_t server_e[RSA_MAX_BYTES]; size_t server_e_len;
};

/* ---- one framed message in, one out ---- */

static esp_err_t send_msg(atv_tls_t *t, const uint8_t *buf, int len)
{
    if (len < 0) {
        return ESP_ERR_INVALID_SIZE;
    }
    int sent = 0;
    while (sent < len) {
        int w = atv_tls_write(t, buf + sent, (size_t)(len - sent));
        if (w == MBEDTLS_ERR_SSL_WANT_READ || w == MBEDTLS_ERR_SSL_WANT_WRITE) {
            /* Yield: this runs at priority 5 on core 0, and spinning there
             * starves the idle task and trips the watchdog */
            vTaskDelay(1);
            continue;
        }
        if (w <= 0) {
            ESP_LOGE(TAG, "write failed -0x%04x", (unsigned)-w);
            return ESP_FAIL;
        }
        sent += w;
    }
    return ESP_OK;
}

/* Reads until one whole frame is available. polo is a strict request/response
 * ladder with no unsolicited traffic, so exactly one reply is expected. */
static esp_err_t recv_msg(atv_tls_t *t, polo_msg_type_t *type, uint32_t *status)
{
    uint8_t buf[RX_BUF_SZ];
    size_t  len = 0;
    int64_t deadline = esp_timer_get_time() + (int64_t)PAIR_REPLY_MS * 1000;

    for (;;) {
        const uint8_t *body;
        size_t         body_len, frame_len;
        int r = atv_frame_split(buf, len, &body, &body_len, &frame_len);
        if (r < 0) {
            ESP_LOGE(TAG, "malformed frame");
            return ESP_FAIL;
        }
        if (r == 1) {
            return polo_decode(body, body_len, type, status) == 0 ? ESP_OK : ESP_FAIL;
        }
        if (len == sizeof(buf)) {
            ESP_LOGE(TAG, "reply larger than %d bytes", RX_BUF_SZ);
            return ESP_FAIL;
        }
        int got = atv_tls_read(t, buf + len, sizeof(buf) - len);
        if (got == MBEDTLS_ERR_SSL_WANT_READ || got == MBEDTLS_ERR_SSL_WANT_WRITE ||
            got == MBEDTLS_ERR_SSL_TIMEOUT) {
            /* Retryable, not fatal: a record split across TCP segments trips the
             * read timeout, and treating that as failure throws away a valid
             * pairing window while the code is still on the screen. Bounded by
             * an overall deadline instead. */
            if (esp_timer_get_time() > deadline) {
                ESP_LOGE(TAG, "TV stopped answering");
                return ESP_ERR_TIMEOUT;
            }
            vTaskDelay(1);
            continue;
        }
        if (got <= 0) {
            ESP_LOGE(TAG, "read failed -0x%04x", (unsigned)-got);
            return ESP_FAIL;
        }
        len += (size_t)got;
    }
}

static esp_err_t exchange(atv_tls_t *t, const uint8_t *out, int out_len,
                          polo_msg_type_t expect)
{
    esp_err_t err = send_msg(t, out, out_len);
    if (err != ESP_OK) {
        return err;
    }
    polo_msg_type_t type;
    uint32_t        status;
    err = recv_msg(t, &type, &status);
    if (err != ESP_OK) {
        return err;
    }
    if (status != POLO_STATUS_OK) {
        ESP_LOGE(TAG, "TV replied status %u", (unsigned)status);
        return status == POLO_STATUS_BAD_SECRET ? ESP_ERR_INVALID_RESPONSE : ESP_FAIL;
    }
    if (type != expect) {
        ESP_LOGE(TAG, "expected message %d, got %d", (int)expect, (int)type);
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* ---- identity from the TV's certificate ----
 *
 * The subject encodes both, in one of two shapes:
 *   CN=atvremote/<a>/<b>/<model>/<mac>
 *   dnQualifier=<a>/<b>/<model>/  CN=atvremote/<mac>
 * so the MAC is the last '/' component of CN, and the name is the last non-empty
 * component of dnQualifier when present, otherwise the second-to-last of CN. */
static void identity_from_cert(const mbedtls_x509_crt *cert,
                               char *name, size_t name_len,
                               char *mac, size_t mac_len)
{
    char dn[512];
    if (mbedtls_x509_dn_gets(dn, sizeof(dn), &cert->subject) < 0) {
        return;
    }
    ESP_LOGD(TAG, "peer subject: %s", dn);

    char cn[192] = {0};
    char dq[192] = {0};
    for (char *p = dn; *p; p++) {
        if (strncmp(p, "CN=", 3) == 0 && (p == dn || p[-1] == ' ')) {
            const char *e = strstr(p, ", ");
            size_t n = e ? (size_t)(e - p - 3) : strlen(p + 3);
            if (n >= sizeof(cn)) n = sizeof(cn) - 1;
            /* Cleared first: a second, shorter match would otherwise leave the
             * tail of the first behind, and the MAC is the key the whole device
             * list is built on - a silently corrupted one never recovers. */
            memset(cn, 0, sizeof(cn));
            memcpy(cn, p + 3, n);
        } else if (strncmp(p, "dnQualifier=", 12) == 0) {
            const char *e = strstr(p, ", ");
            size_t n = e ? (size_t)(e - p - 12) : strlen(p + 12);
            if (n >= sizeof(dq)) n = sizeof(dq) - 1;
            memset(dq, 0, sizeof(dq));
            memcpy(dq, p + 12, n);
        }
    }

    if (mac != NULL && mac_len > 0) {
        const char *last = strrchr(cn, '/');
        snprintf(mac, mac_len, "%s", last ? last + 1 : "");
    }
    if (name != NULL && name_len > 0) {
        name[0] = '\0';
        if (dq[0] != '\0') {
            /* trailing empty component is normal, so walk back past it */
            size_t l = strlen(dq);
            while (l > 0 && dq[l - 1] == '/') dq[--l] = '\0';
            const char *last = strrchr(dq, '/');
            snprintf(name, name_len, "%s", last ? last + 1 : dq);
        } else {
            char *last = strrchr(cn, '/');
            if (last != NULL) {
                *last = '\0';
                char *prev = strrchr(cn, '/');
                snprintf(name, name_len, "%s", prev ? prev + 1 : cn);
            }
        }
    }
}

esp_err_t atv_identify(const char *host, const char *cert_pem, const char *key_pem,
                       char *name, size_t name_len, char *mac, size_t mac_len)
{
    atv_tls_cfg_t cfg = {
        .host = host, .port = PAIR_PORT, .cert_pem = cert_pem, .key_pem = key_pem,
        .connect_ms = CONNECT_MS, .handshake_ms = HANDSHAKE_MS,
        .read_ms = READ_MS, .send_ms = SEND_MS,
    };
    atv_tls_t tls;
    esp_err_t err = atv_tls_connect(&tls, &cfg);
    if (err != ESP_OK) {
        /* 6467 accepts any certificate, so a rejected handshake here is not
         * "unpaired" - it is a TV that is not answering properly. */
        return err == ESP_ERR_NOT_FOUND ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }

    const mbedtls_x509_crt *peer = atv_tls_peer_cert(&tls);
    if (peer == NULL) {
        ESP_LOGE(TAG, "no peer certificate");
        atv_tls_free(&tls);
        return ESP_FAIL;
    }
    identity_from_cert(peer, name, name_len, mac, mac_len);
    atv_tls_free(&tls);

    if (mac != NULL && mac[0] == '\0') {
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* ---- pairing ---- */

esp_err_t atv_pair_begin(const char *host, const char *cert_pem, const char *key_pem,
                         const char *client_name, atv_pair_t *out)
{
    if (host == NULL || cert_pem == NULL || key_pem == NULL ||
        client_name == NULL || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    atv_pair_t h = calloc(1, sizeof(*h));
    if (h == NULL) {
        return ESP_ERR_NO_MEM;
    }

    atv_tls_cfg_t cfg = {
        .host = host, .port = PAIR_PORT, .cert_pem = cert_pem, .key_pem = key_pem,
        .connect_ms = CONNECT_MS, .handshake_ms = HANDSHAKE_MS,
        .read_ms = READ_MS, .send_ms = SEND_MS,
    };
    esp_err_t err = atv_tls_connect(&h->tls, &cfg);
    if (err != ESP_OK) {
        free(h);
        return err == ESP_ERR_NOT_FOUND ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }

    /* Both keys are read now: the peer certificate pointer is only guaranteed
     * until a renegotiation, and the digest is not computed until the code
     * arrives, possibly a minute later. */
    const mbedtls_x509_crt *peer = atv_tls_peer_cert(&h->tls);
    if (peer == NULL) {
        ESP_LOGE(TAG, "no peer certificate");
        atv_pair_close(h);
        return ESP_FAIL;
    }
    int cn = atv_tls_rsa_bytes(&h->tls.own_cert.pk, true,  h->client_n, RSA_MAX_BYTES);
    int ce = atv_tls_rsa_bytes(&h->tls.own_cert.pk, false, h->client_e, RSA_MAX_BYTES);
    int sn = atv_tls_rsa_bytes(&peer->pk,           true,  h->server_n, RSA_MAX_BYTES);
    int se = atv_tls_rsa_bytes(&peer->pk,           false, h->server_e, RSA_MAX_BYTES);
    if (cn < 0 || ce < 0 || sn < 0 || se < 0) {
        ESP_LOGE(TAG, "could not read both RSA keys");
        atv_pair_close(h);
        return ESP_FAIL;
    }
    h->client_n_len = (size_t)cn; h->client_e_len = (size_t)ce;
    h->server_n_len = (size_t)sn; h->server_e_len = (size_t)se;

    uint8_t buf[192];
    err = exchange(&h->tls, buf, polo_enc_pairing_request(buf, sizeof(buf), client_name),
                   POLO_MSG_PAIRING_REQUEST_ACK);
    if (err == ESP_OK) {
        err = exchange(&h->tls, buf, polo_enc_options(buf, sizeof(buf)),
                       POLO_MSG_OPTIONS);
    }
    if (err == ESP_OK) {
        /* The TV puts the code on screen when it acknowledges this */
        err = exchange(&h->tls, buf, polo_enc_configuration(buf, sizeof(buf)),
                       POLO_MSG_CONFIGURATION_ACK);
    }
    if (err != ESP_OK) {
        atv_pair_close(h);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "pairing started, code is on the TV");
    *out = h;
    return ESP_OK;
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Spoken codes arrive with spaces, dashes and mixed case */
static int normalise_code(const char *in, uint8_t *out_bytes)
{
    int n = 0;
    int nib[POLO_CODE_LEN];

    /* Reads the whole string rather than stopping at six digits: a seventh means
     * it was misheard, and silently taking the first six would send a wrong code
     * that looks right. */
    for (const char *p = in; *p != '\0'; p++) {
        if (*p == ' ' || *p == '-' || *p == '.') {
            continue;
        }
        int v = hex_nibble(*p);
        if (v < 0 || n >= POLO_CODE_LEN) {
            return -1;
        }
        nib[n++] = v;
    }
    if (n != POLO_CODE_LEN) {
        return -1;
    }
    for (int i = 0; i < POLO_CODE_LEN / 2; i++) {
        out_bytes[i] = (uint8_t)((nib[i * 2] << 4) | nib[i * 2 + 1]);
    }
    return 0;
}

esp_err_t atv_pair_finish(atv_pair_t h, const char *code)
{
    if (h == NULL || code == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t code_bytes[POLO_CODE_LEN / 2];
    if (normalise_code(code, code_bytes) != 0) {
        ESP_LOGW(TAG, "\"%s\" is not six hexadecimal characters", code);
        return ESP_ERR_INVALID_ARG;
    }

    /* SHA-256 over both keys and the last two bytes of the code. The first byte
     * is a checksum over the digest and is not part of it. */
    uint8_t digest[POLO_SECRET_LEN];
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);
    mbedtls_sha256_update(&sha, h->client_n, h->client_n_len);
    mbedtls_sha256_update(&sha, h->client_e, h->client_e_len);
    mbedtls_sha256_update(&sha, h->server_n, h->server_n_len);
    mbedtls_sha256_update(&sha, h->server_e, h->server_e_len);
    mbedtls_sha256_update(&sha, code_bytes + 1, sizeof(code_bytes) - 1);
    mbedtls_sha256_finish(&sha, digest);
    mbedtls_sha256_free(&sha);

    /* Checked before anything is sent, so a misheard code costs one hash and no
     * packets - and cannot be used to guess against the TV. */
    if (digest[0] != code_bytes[0]) {
        ESP_LOGW(TAG, "code checksum does not match; misheard");
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t buf[POLO_SECRET_LEN + 32];
    esp_err_t err = exchange(&h->tls, buf,
                             polo_enc_secret(buf, sizeof(buf), digest),
                             POLO_MSG_SECRET_ACK);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "TV refused the secret");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "paired");
    return ESP_OK;
}

void atv_pair_close(atv_pair_t h)
{
    if (h == NULL) {
        return;
    }
    atv_tls_free(&h->tls);
    free(h);
}
