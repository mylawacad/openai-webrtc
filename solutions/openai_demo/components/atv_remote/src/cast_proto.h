/* Cast v2 wire format, port 8009.
 *
 * Pure C, no ESP-IDF dependency, so it can be unit-tested on the host against
 * golden vectors captured from a real television.
 *
 * A CastMessage is a thin protobuf envelope around a JSON payload:
 *   1 protocol_version varint  (CASTV2_1_0 = 0)
 *   2 source_id        string
 *   3 destination_id   string
 *   4 namespace        string
 *   5 payload_type     varint  (STRING = 0)
 *   6 payload_utf8     string
 * Framed as a 4-byte BIG-ENDIAN length followed by the message. Note this is a
 * different framing from the remote channel on 6466, which uses a varint.
 *
 * All fields are proto2 `required`, so protocol_version and payload_type are on
 * the wire even though both are zero.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CAST_NS_CONNECTION "urn:x-cast:com.google.cast.tp.connection"
#define CAST_NS_HEARTBEAT  "urn:x-cast:com.google.cast.tp.heartbeat"
#define CAST_NS_RECEIVER   "urn:x-cast:com.google.cast.receiver"
#define CAST_NS_MEDIA      "urn:x-cast:com.google.cast.media"

/* The platform endpoint, always present. Running apps get a transport id that
 * is a UUID and changes every time the app is relaunched. */
#define CAST_PLATFORM_ID "receiver-0"
#define CAST_SENDER_ID   "sender-0"

/* Writes one framed CastMessage. Returns bytes written, or -1 if it would not
 * fit in cap. */
int cast_enc(uint8_t *out, size_t cap, const char *source, const char *dest,
             const char *ns, const char *payload);

/* Splits the 4-byte big-endian length prefix off a stream buffer.
 * Returns 1 and fills body, body_len and frame_len when a whole frame is
 * present, 0 when more bytes are needed, -1 when the prefix is implausible. */
int cast_frame_split(const uint8_t *buf, size_t len, const uint8_t **body,
                     size_t *body_len, size_t *frame_len);

/* Extracts the namespace and JSON payload from one unframed CastMessage body.
 * Both outputs are NUL-terminated copies; either pointer may be NULL to skip
 * that field. Returns 0 on success, -1 on a malformed message or if a field
 * would not fit. */
int cast_decode(const uint8_t *in, size_t len, char *ns, size_t ns_cap,
                char *payload, size_t payload_cap);

#ifdef __cplusplus
}
#endif
