/* Android TV Remote v2 client for ESP-IDF.
 *
 * Talks to a Google TV over TLS on port 6466 using an embedded client
 * certificate. The certificate is the identity and one pairs with any number of
 * televisions; pairing itself is atv_pair.h, on port 6467, and runs on the
 * device.
 *
 * Transport is raw mbedTLS rather than esp_tls. The TV presents a self-signed
 * certificate, and esp_tls in IDF v5.x refuses to connect without a CA unless
 * CONFIG_ESP_TLS_SKIP_SERVER_CERT_VERIFY is set -- which is global and would
 * also disable verification for the OpenAI HTTPS calls. Owning the mbedTLS
 * config keeps MBEDTLS_SSL_VERIFY_NONE scoped to this one connection.
 *
 * Measured behaviour this API is shaped around (docs/google-tv-voice-control.md):
 *   - the whole play sequence must run inside ONE session; the TV drifts back to
 *     its launcher, and a keypress sent on a fresh connection lands on the home
 *     screen instead of the app
 *   - the first command after connecting can be dropped, hence the warm-up
 *   - this channel reports no screen state at all, so nothing here waits on it.
 *     What is actually playing comes from the Cast channel - cast_client.h
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "atv_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Time to wait after the handshake before the first command is accepted. */
#define ATV_WARMUP_MS 6000

typedef struct {
    const char *host;     /* TV address, e.g. "192.168.0.187" */
    const char *cert_pem; /* embedded client certificate, NUL-terminated */
    const char *key_pem;  /* embedded private key, NUL-terminated       */
} atv_cfg_t;

typedef struct atv_handle_s *atv_handle_t;

/* Connects, completes the configure / set_active handshake, then warms up.
 * *out is untouched unless this returns ESP_OK.
 *
 *   ESP_ERR_NOT_FOUND      the television did not answer - off, asleep or moved
 *   ESP_ERR_INVALID_STATE  it answered and rejected our certificate: we are NOT
 *                          paired with it. These two need opposite responses,
 *                          so they are never collapsed into one failure.
 *   ESP_ERR_TIMEOUT        connected, but the handshake never completed
 *
 * Every failure path frees what it allocated, EXCEPT one: if the session task
 * has already started and will not exit within the join window, the handle and
 * its socket are deliberately leaked rather than freed under a live task. */
esp_err_t atv_open(const atv_cfg_t *cfg, atv_handle_t *out);

/* Stops the session task, joins it, then tears everything down. Safe to call
 * with NULL. The handle is invalid on return either way -- but if the task does
 * not exit within the join window, nothing is freed and it keeps running: a
 * leak is recoverable, a use-after-free is not. */
void atv_close(atv_handle_t h);

/* True while the handshake has completed and the link is still up. */
bool atv_is_ready(atv_handle_t h);

/* Power state as last reported by the TV. Advisory only. */
bool atv_is_on(atv_handle_t h);

/* Launches an app link: a package name, or an https deep link.
 * android-app:// and intent:// URIs were measured as no-ops on Google TV. */
esp_err_t atv_launch(atv_handle_t h, const char *app_link);

/* Injects a single keypress (ATV_KEY_* from atv_proto.h). */
esp_err_t atv_key(atv_handle_t h, uint32_t keycode);

#ifdef __cplusplus
}
#endif
