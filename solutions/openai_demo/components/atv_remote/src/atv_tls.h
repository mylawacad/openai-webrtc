/* TLS to a Google TV
 *
 * Shared by all three channels: the remote (6466) and pairing (6467) present a
 * client certificate, Cast (8009) connects anonymously. All three talk to a
 * self-signed peer.
 *
 * The server certificate is not verified - MBEDTLS_SSL_VERIFY_NONE, scoped to
 * these sockets rather than set globally as esp_tls would require. On 6466 and
 * 6467 our own certificate is what authenticates us, and it only works on TVs it
 * has been paired with. On 8009 there is no authentication at all: anything on
 * the LAN can read playback state and press pause, which is a property of the
 * television, not of this code.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/pk.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    mbedtls_net_context      net;
    mbedtls_ssl_context      ssl;
    mbedtls_ssl_config       conf;
    mbedtls_x509_crt         own_cert;
    mbedtls_pk_context       own_key;
    mbedtls_entropy_context  entropy;
    mbedtls_ctr_drbg_context drbg;
    bool                     up;
} atv_tls_t;

typedef struct {
    const char *host;
    const char *port;
    /* Both NULL connects anonymously, which is what the Cast channel (8009)
     * wants; the remote and pairing channels present a certificate. Supplying
     * one without the other is rejected. */
    const char *cert_pem;
    const char *key_pem;
    int         connect_ms;   /* bounded TCP connect */
    int         handshake_ms; /* bound on the whole TLS handshake */
    int         read_ms;      /* mbedTLS read timeout, retryable */
    int         send_ms;      /* SO_SNDTIMEO; a stalled write should fail */
} atv_tls_cfg_t;

/* Connects and completes the handshake.
 *
 * ESP_ERR_NOT_FOUND    could not reach the host at all
 * ESP_ERR_INVALID_STATE the TV rejected our certificate - we are NOT paired
 * ESP_ERR_TIMEOUT      handshake did not finish in time
 * ESP_ERR_INVALID_ARG  the embedded certificate or key would not parse
 *
 * The difference between NOT_FOUND and INVALID_STATE matters: one means the TV
 * is off, the other means it no longer knows us, and they need opposite
 * responses. */
esp_err_t atv_tls_connect(atv_tls_t *t, const atv_tls_cfg_t *cfg);

/* Frees everything. Safe on a partially built or already freed context. */
void atv_tls_free(atv_tls_t *t);

/* Raw mbedTLS return values, so callers can distinguish WANT_READ / TIMEOUT
 * from a dead connection. */
int atv_tls_read(atv_tls_t *t, uint8_t *buf, size_t len);
int atv_tls_write(atv_tls_t *t, const uint8_t *buf, size_t len);

/* RSA modulus and exponent of a public key, minimal-length big-endian with no
 * leading zero bytes - the form the pairing hash is defined over. DER's leading
 * 0x00 and mbedtls_rsa_export_raw()'s zero padding are both wrong here.
 *
 * Returns the number of bytes written, or -1. */
int atv_tls_rsa_bytes(const mbedtls_pk_context *pk, bool modulus,
                      uint8_t *out, size_t cap);

/* The peer's certificate, valid only while the connection is up and only until
 * a renegotiation. Copy anything needed out of it immediately. */
const mbedtls_x509_crt *atv_tls_peer_cert(atv_tls_t *t);

#ifdef __cplusplus
}
#endif
