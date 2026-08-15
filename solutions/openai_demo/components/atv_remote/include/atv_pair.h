/* Pairing a Google TV from the device, port 6467
 *
 * The TV shows a six-character code and a human reads it out. That is the whole
 * reason this can live on a device with one button: the code arrives by voice.
 *
 * One client certificate can be paired with any number of TVs, so nothing is
 * generated here - pairing registers whichever certificate the TLS connection
 * presented.
 *
 * This example code is in the Public Domain (or CC0 licensed, at your option.)
 */

#pragma once

#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* MAC as printed in the TV's certificate, "DC:E5:5B:9F:E8:AB" */
#define ATV_MAC_LEN  20
#define ATV_NAME_LEN 48

typedef struct atv_pair_s *atv_pair_t;

/**
 * @brief  Ask a TV who it is, without pairing
 *
 * @note   Opens TLS to 6467, reads the identity out of the TV's own certificate
 *         and closes again. Nothing appears on screen. Works whether or not we
 *         are paired, because the certificate is presented before anything is
 *         checked.
 *
 *         The MAC is the only stable key: the friendly name is editable in the
 *         TV's settings, so pairings keyed on it orphan the day someone renames
 *         the television.
 *
 * @param[in]   host      Address of the TV
 * @param[in]   cert_pem  Our client certificate
 * @param[in]   key_pem   Our private key
 * @param[out]  name      Name the TV calls itself, may be NULL
 * @param[in]   name_len  Capacity of name
 * @param[out]  mac       MAC from the certificate, may be NULL
 * @param[in]   mac_len   Capacity of mac
 *
 * @return
 *      - ESP_OK             Identity read
 *      - ESP_ERR_NOT_FOUND  Could not reach the TV
 *      - Others             Reached it but could not read an identity
 */
esp_err_t atv_identify(const char *host, const char *cert_pem, const char *key_pem,
                       char *name, size_t name_len, char *mac, size_t mac_len);

/**
 * @brief  Start pairing; the TV displays a code
 *
 * @note   Blocks for several seconds. On success the connection is left open and
 *         idle, waiting for atv_pair_finish(). Nothing in the protocol polls it,
 *         so the caller owns the timeout and must close it if no code arrives.
 *
 * @param[in]   host         Address of the TV
 * @param[in]   cert_pem     Our client certificate
 * @param[in]   key_pem      Our private key
 * @param[in]   client_name  What the TV shows under Remotes & Accessories
 * @param[out]  out          Session, to be passed to finish or close
 *
 * @return
 *      - ESP_OK             A code is now on the TV
 *      - ESP_ERR_NOT_FOUND  Could not reach the TV
 *      - Others             The TV refused to start pairing
 */
esp_err_t atv_pair_begin(const char *host, const char *cert_pem, const char *key_pem,
                         const char *client_name, atv_pair_t *out);

/**
 * @brief  Finish pairing with the code from the screen
 *
 * @note   The first two characters of the code are a checksum over the hash, so
 *         a misheard code is rejected here without a single byte being sent. The
 *         session stays usable, and the caller may simply ask for the code
 *         again - which matters, because the code arrives by voice.
 *
 * @param[in]  h     Session from atv_pair_begin()
 * @param[in]  code  Six hexadecimal characters, case and spacing insensitive
 *
 * @return
 *      - ESP_OK              Paired
 *      - ESP_ERR_INVALID_ARG Code was misheard; nothing was sent, try again
 *      - Others              The TV rejected it or the link died; session dead
 */
esp_err_t atv_pair_finish(atv_pair_t h, const char *code);

/**
 * @brief  Close a pairing session
 */
void atv_pair_close(atv_pair_t h);

#ifdef __cplusplus
}
#endif
