#include "atv_tls.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define TAG "ATV_TLS"

/* Bounded replacement for mbedtls_net_connect(), which blocks with no timeout.
 * CONFIG_LWIP_TCP_SYNMAXRTX=12 against a backoff table that left-shifts the RTO
 * means an unreachable host would hold the caller for minutes. */
static int connect_bounded(mbedtls_net_context *net, const char *host,
                           const char *port, int timeout_ms)
{
    struct addrinfo hints = {
        .ai_family   = AF_UNSPEC,
        .ai_socktype = SOCK_STREAM,
        .ai_protocol = IPPROTO_TCP,
    };
    struct addrinfo *list = NULL;
    int rc = MBEDTLS_ERR_NET_UNKNOWN_HOST;

    if (getaddrinfo(host, port, &hints, &list) != 0 || list == NULL) {
        return MBEDTLS_ERR_NET_UNKNOWN_HOST;
    }

    /* One deadline for the whole call, not one per address */
    const int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;

    for (struct addrinfo *ai = list; ai != NULL; ai = ai->ai_next) {
        int64_t left_us = deadline - esp_timer_get_time();
        if (left_us <= 0) {
            rc = MBEDTLS_ERR_NET_CONNECT_FAILED;
            break;
        }

        int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            rc = MBEDTLS_ERR_NET_SOCKET_FAILED;
            continue;
        }

        /* Both are checked because both failure modes are silent: without
         * O_NONBLOCK the timeout is absent, and a failed restore leaves the
         * socket non-blocking, which makes SO_SNDTIMEO meaningless. */
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            close(fd);
            rc = MBEDTLS_ERR_NET_SOCKET_FAILED;
            continue;
        }

        int r = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (r != 0 && errno == EINPROGRESS) {
            fd_set wfds;
            FD_ZERO(&wfds);
            FD_SET(fd, &wfds);
            struct timeval to = {
                .tv_sec  = (time_t)(left_us / 1000000),
                .tv_usec = (suseconds_t)(left_us % 1000000),
            };
            /* writefds alone is right: lwIP's err_tcp fires SENDPLUS as well as
             * ERROR, so a refused connection wakes the write set and fails fast */
            int s = select(fd + 1, NULL, &wfds, NULL, &to);
            if (s > 0) {
                int       err = 0;
                socklen_t len = sizeof(err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0) {
                    r = 0;
                } else {
                    r = -1;
                }
            } else {
                r = -1;
            }
        }

        if (r == 0 && fcntl(fd, F_SETFL, flags) == 0) {
            net->fd = fd;
            freeaddrinfo(list);
            return 0;
        }
        close(fd);
        rc = MBEDTLS_ERR_NET_CONNECT_FAILED;
    }

    freeaddrinfo(list);
    return rc;
}

void atv_tls_free(atv_tls_t *t)
{
    if (t == NULL) {
        return;
    }
    if (t->up) {
        mbedtls_ssl_close_notify(&t->ssl);
        t->up = false;
    }
    mbedtls_net_free(&t->net);
    mbedtls_ssl_free(&t->ssl);
    mbedtls_ssl_config_free(&t->conf);
    mbedtls_x509_crt_free(&t->own_cert);
    mbedtls_pk_free(&t->own_key);
    mbedtls_ctr_drbg_free(&t->drbg);
    mbedtls_entropy_free(&t->entropy);
}

esp_err_t atv_tls_connect(atv_tls_t *t, const atv_tls_cfg_t *cfg)
{
    if (t == NULL || cfg == NULL || cfg->host == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    /* Anonymous is a deliberate choice, not a missing field: the Cast channel
     * takes no client certificate. Half a pair is always a mistake. */
    if ((cfg->cert_pem == NULL) != (cfg->key_pem == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(t, 0, sizeof(*t));
    mbedtls_net_init(&t->net);
    mbedtls_ssl_init(&t->ssl);
    mbedtls_ssl_config_init(&t->conf);
    mbedtls_x509_crt_init(&t->own_cert);
    mbedtls_pk_init(&t->own_key);
    mbedtls_entropy_init(&t->entropy);
    mbedtls_ctr_drbg_init(&t->drbg);

    int ret = mbedtls_ctr_drbg_seed(&t->drbg, mbedtls_entropy_func, &t->entropy,
                                    (const unsigned char *)"atv_tls", 7);
    if (ret != 0) {
        ESP_LOGE(TAG, "drbg seed failed -0x%04x", (unsigned)-ret);
        atv_tls_free(t);
        return ESP_FAIL;
    }

    if (cfg->cert_pem != NULL) {
        /* PEM parsing counts the terminating NUL */
        ret = mbedtls_x509_crt_parse(&t->own_cert, (const unsigned char *)cfg->cert_pem,
                                     strlen(cfg->cert_pem) + 1);
        if (ret == 0) {
            ret = mbedtls_pk_parse_key(&t->own_key, (const unsigned char *)cfg->key_pem,
                                       strlen(cfg->key_pem) + 1, NULL, 0,
                                       mbedtls_ctr_drbg_random, &t->drbg);
        }
        if (ret != 0) {
            ESP_LOGE(TAG, "client certificate or key would not parse -0x%04x", (unsigned)-ret);
            atv_tls_free(t);
            return ESP_ERR_INVALID_ARG;
        }
    }

    ESP_LOGI(TAG, "connecting to %s:%s", cfg->host, cfg->port);
    ret = connect_bounded(&t->net, cfg->host, cfg->port, cfg->connect_ms);
    if (ret != 0) {
        ESP_LOGW(TAG, "could not reach %s:%s (-0x%04x)", cfg->host, cfg->port,
                 (unsigned)-ret);
        atv_tls_free(t);
        return ESP_ERR_NOT_FOUND;
    }

    /* Send timeout only. SO_RCVTIMEO must NOT be set: the socket is blocking, so
     * net_would_block() returns 0 and lwIP's EWOULDBLOCK-on-timeout surfaces as
     * a fatal MBEDTLS_ERR_NET_RECV_FAILED. Read timeouts come from the mbedTLS
     * layer below instead. A stalled write, by contrast, should fail. */
    struct timeval snd_to = {
        .tv_sec  = cfg->send_ms / 1000,
        .tv_usec = (cfg->send_ms % 1000) * 1000,
    };
    setsockopt(t->net.fd, SOL_SOCKET, SO_SNDTIMEO, &snd_to, sizeof(snd_to));

    ret = mbedtls_ssl_config_defaults(&t->conf, MBEDTLS_SSL_IS_CLIENT,
                                      MBEDTLS_SSL_TRANSPORT_STREAM,
                                      MBEDTLS_SSL_PRESET_DEFAULT);
    if (ret != 0) {
        atv_tls_free(t);
        return ESP_FAIL;
    }
    mbedtls_ssl_conf_authmode(&t->conf, MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_rng(&t->conf, mbedtls_ctr_drbg_random, &t->drbg);
    mbedtls_ssl_conf_read_timeout(&t->conf, cfg->read_ms);

    ret = 0;
    if (cfg->cert_pem != NULL) {
        ret = mbedtls_ssl_conf_own_cert(&t->conf, &t->own_cert, &t->own_key);
    }
    if (ret == 0) {
        ret = mbedtls_ssl_setup(&t->ssl, &t->conf);
    }
    if (ret != 0) {
        ESP_LOGE(TAG, "ssl setup failed -0x%04x", (unsigned)-ret);
        atv_tls_free(t);
        return ESP_FAIL;
    }
    /* f_recv_timeout is what makes conf_read_timeout effective and turns a slow
     * peer into a retryable MBEDTLS_ERR_SSL_TIMEOUT rather than a fatal error */
    mbedtls_ssl_set_bio(&t->ssl, &t->net, mbedtls_net_send, mbedtls_net_recv,
                        mbedtls_net_recv_timeout);

    int64_t deadline = esp_timer_get_time() + (int64_t)cfg->handshake_ms * 1000;
    while ((ret = mbedtls_ssl_handshake(&t->ssl)) != 0) {
        if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE ||
            ret == MBEDTLS_ERR_SSL_TIMEOUT) {
            if (esp_timer_get_time() > deadline) {
                ESP_LOGE(TAG, "handshake did not finish in %d ms", cfg->handshake_ms);
                atv_tls_free(t);
                return ESP_ERR_TIMEOUT;
            }
            vTaskDelay(1);
            continue;
        }
        /* The TV rejects an unknown client certificate by sending a fatal alert,
         * and that - only that - means "we are not paired". Everything else here
         * is the transport giving up: a television in standby accepts the TCP
         * connection and then resets, which looks nothing like a refusal and
         * needs the opposite answer. Calling that "not paired" sends a parent to
         * re-pair a television that is merely asleep, and skips the rescan that
         * would have fixed a changed address. */
        if (ret == MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE) {
            ESP_LOGW(TAG, "handshake refused: not paired with this TV");
            atv_tls_free(t);
            return ESP_ERR_INVALID_STATE;
        }
        ESP_LOGW(TAG, "handshake failed -0x%04x (asleep or gone?)", (unsigned)-ret);
        atv_tls_free(t);
        return ESP_ERR_NOT_FOUND;
    }

    t->up = true;
    return ESP_OK;
}

int atv_tls_read(atv_tls_t *t, uint8_t *buf, size_t len)
{
    return mbedtls_ssl_read(&t->ssl, buf, len);
}

int atv_tls_write(atv_tls_t *t, const uint8_t *buf, size_t len)
{
    return mbedtls_ssl_write(&t->ssl, buf, len);
}

const mbedtls_x509_crt *atv_tls_peer_cert(atv_tls_t *t)
{
    /* NULL unless CONFIG_MBEDTLS_SSL_KEEP_PEER_CERTIFICATE is set. Unaffected by
     * VERIFY_NONE - mbedTLS still parses and stores the certificate. */
    return t != NULL && t->up ? mbedtls_ssl_get_peer_cert(&t->ssl) : NULL;
}

int atv_tls_rsa_bytes(const mbedtls_pk_context *pk, bool modulus,
                      uint8_t *out, size_t cap)
{
    if (pk == NULL || out == NULL) {
        return -1;
    }
    /* mbedtls_pk_rsa() is an unchecked cast, so the type must be confirmed */
    if (mbedtls_pk_get_type(pk) != MBEDTLS_PK_RSA) {
        ESP_LOGE(TAG, "key is not RSA");
        return -1;
    }
    const mbedtls_rsa_context *rsa = mbedtls_pk_rsa(*pk);

    mbedtls_mpi v;
    mbedtls_mpi_init(&v);

    int ret = modulus ? mbedtls_rsa_export(rsa, &v, NULL, NULL, NULL, NULL)
                      : mbedtls_rsa_export(rsa, NULL, NULL, NULL, NULL, &v);
    if (ret != 0) {
        mbedtls_mpi_free(&v);
        return -1;
    }

    /* Minimal length, no leading zeros. mbedtls_rsa_export_raw() pads to a fixed
     * width and DER prepends 0x00 to a modulus whose top bit is set; both would
     * change the digest. */
    size_t n = mbedtls_mpi_size(&v);
    if (n == 0 || n > cap) {
        mbedtls_mpi_free(&v);
        return -1;
    }
    ret = mbedtls_mpi_write_binary(&v, out, n);
    mbedtls_mpi_free(&v);

    return ret == 0 ? (int)n : -1;
}
