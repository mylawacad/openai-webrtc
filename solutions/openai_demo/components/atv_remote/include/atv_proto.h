/* Android TV Remote v2 wire format.
 *
 * Pure C, no ESP-IDF dependency, so it can be unit-tested on the host against
 * golden vectors produced by the reference Python implementation.
 *
 * Field numbers verified against remotemessage.proto (androidtvremote2):
 *   RemoteMessage: configure=1 set_active=2 error=3 ping_req=8 ping_resp=9
 *                  key_inject=10 start=40 app_link_launch=90
 *   RemoteConfigure:  code1=1 device_info=2
 *   RemoteDeviceInfo: model=1 vendor=2 unknown1=3 unknown2=4 package_name=5 app_version=6
 *   RemoteSetActive:  active=1
 *   RemotePingReq:    val1=1 val2=2
 *   RemotePingResp:   val1=1
 *   RemoteKeyInject:  key_code=1 direction=2
 *   RemoteAppLinkLaunchRequest: app_link=1
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The feature bitmask the reference clients send in configure/set_active.
 * VOICE=2^3, VOLUME=2^6, APP_LINK=2^9 are all inside it. */
#define ATV_FEATURES 622

/* RemoteDirection */
#define ATV_DIR_SHORT 3

/* Keycodes we actually use (full list in TvKeys.txt upstream) */
#define ATV_KEY_HOME         3
#define ATV_KEY_BACK         4
#define ATV_KEY_DPAD_UP     19
#define ATV_KEY_DPAD_DOWN   20
#define ATV_KEY_DPAD_LEFT   21
#define ATV_KEY_DPAD_RIGHT  22
#define ATV_KEY_DPAD_CENTER 23
#define ATV_KEY_VOLUME_UP   24
#define ATV_KEY_VOLUME_DOWN 25
#define ATV_KEY_POWER       26
#define ATV_KEY_PLAY_PAUSE  85

typedef enum {
    ATV_MSG_OTHER = 0,
    ATV_MSG_CONFIGURE,   /* TV asks us to configure  */
    ATV_MSG_SET_ACTIVE,  /* TV acknowledges          */
    ATV_MSG_PING_REQ,    /* must be answered         */
    ATV_MSG_START,       /* carries is_on            */
    ATV_MSG_ERROR,
} atv_msg_type_t;

/* --- varint --- */

/* Writes v as a protobuf varint. Returns bytes written (1..5). */
size_t atv_varint_put(uint8_t *out, uint32_t v);

/* Reads a varint. Returns 0 on success and sets *consumed, -1 if truncated. */
int atv_varint_get(const uint8_t *in, size_t len, uint32_t *val, size_t *consumed);

/* --- encoders ---
 * Each writes a complete framed message: outer varint length prefix followed by
 * the serialized RemoteMessage, ready to hand to the transport.
 * Returns total bytes written, or -1 if it would not fit in cap.
 */
int atv_enc_configure(uint8_t *out, size_t cap, const char *pkg, const char *ver);
int atv_enc_set_active(uint8_t *out, size_t cap);
int atv_enc_ping_response(uint8_t *out, size_t cap, uint32_t val1);
int atv_enc_key(uint8_t *out, size_t cap, uint32_t keycode, uint32_t direction);
int atv_enc_launch(uint8_t *out, size_t cap, const char *app_link);

/* --- decoder ---
 * Inspects one *unframed* RemoteMessage body (length prefix already stripped).
 * Only the fields we act on are extracted; everything else reports ATV_MSG_OTHER.
 * `val` receives ping val1 for PING_REQ, or is_on for START.
 */
int atv_decode(const uint8_t *in, size_t len, atv_msg_type_t *type, uint32_t *val);

/* Strips the outer length prefix from a stream buffer.
 * Returns 1 and fills body, body_len and frame_len when a whole frame is
 * present, 0 when more bytes are needed, -1 on a malformed prefix. */
int atv_frame_split(const uint8_t *buf, size_t len,
                    const uint8_t **body, size_t *body_len, size_t *frame_len);

#ifdef __cplusplus
}
#endif
