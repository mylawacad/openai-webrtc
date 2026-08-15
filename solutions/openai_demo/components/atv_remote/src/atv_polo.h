/* polo - the Android TV pairing protocol on port 6467
 *
 * A different protobuf from the remote channel, with the same varint length
 * framing, so atv_varint_* and atv_frame_split() are shared. The decoder is NOT:
 * the tags collide with remotemessage and mean different things. `c2 02` is
 * remote_start on 6466 and secret on 6467, so feeding a polo stream to
 * atv_decode() would silently report the TV as switched on.
 *
 * Pure C with no ESP-IDF dependency, so the encoders can be checked against
 * golden vectors on a host.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* OuterMessage.status */
#define POLO_STATUS_OK                200
#define POLO_STATUS_ERROR             400
#define POLO_STATUS_BAD_CONFIGURATION 401
#define POLO_STATUS_BAD_SECRET        402

/* The code shown on the TV: 6 hexadecimal symbols */
#define POLO_CODE_LEN    6
#define POLO_SECRET_LEN  32

typedef enum {
    POLO_MSG_OTHER = 0,
    POLO_MSG_PAIRING_REQUEST_ACK,
    POLO_MSG_OPTIONS,
    POLO_MSG_CONFIGURATION_ACK,
    POLO_MSG_SECRET_ACK,
} polo_msg_type_t;

/* Each writes a complete framed message, length prefix included.
 * Returns bytes written, or -1 if it would not fit in cap. */
int polo_enc_pairing_request(uint8_t *out, size_t cap, const char *client_name);
int polo_enc_options(uint8_t *out, size_t cap);
int polo_enc_configuration(uint8_t *out, size_t cap);
int polo_enc_secret(uint8_t *out, size_t cap, const uint8_t secret[POLO_SECRET_LEN]);

/* Inspects one unframed OuterMessage body.
 * `status` receives OuterMessage.status, which is 200 on every good message and
 * is the only signal for a refusal - a rejected code arrives as
 * POLO_STATUS_BAD_SECRET, not as a distinct message type.
 * Returns 0 on success, -1 on malformed input. */
int polo_decode(const uint8_t *in, size_t len, polo_msg_type_t *type, uint32_t *status);

#ifdef __cplusplus
}
#endif
