/* Cast v2 wire format, port 8009.
 *
 * This example code is in the Public Domain (or CC0 licensed, at your option.)
 */

#include "cast_proto.h"

#include <string.h>

/* A frame larger than this is not something a television legitimately sends;
 * treating it as corruption keeps a bad length prefix from parking the reader
 * on a multi-megabyte read that will never complete. */
#define CAST_FRAME_MAX 65536

static size_t varint_put(uint8_t *out, size_t v)
{
    size_t n = 0;
    do {
        uint8_t b = (uint8_t)(v & 0x7F);
        v >>= 7;
        out[n++] = (uint8_t)(b | (v ? 0x80 : 0));
    } while (v);
    return n;
}

/* Reads a varint. Returns 0 and sets *val and *consumed, or -1 if the buffer
 * ends mid-value or the value is longer than a length field can legitimately
 * be. */
static int varint_get(const uint8_t *in, size_t len, size_t *val, size_t *consumed)
{
    size_t v = 0, shift = 0;
    for (size_t i = 0; i < len; i++) {
        if (shift > 28) {
            return -1;
        }
        v |= (size_t)(in[i] & 0x7F) << shift;
        if ((in[i] & 0x80) == 0) {
            *val = v;
            *consumed = i + 1;
            return 0;
        }
        shift += 7;
    }
    return -1;
}

/* field << 3 | wire type 2, then a length-prefixed payload */
static int put_string(uint8_t *out, size_t cap, size_t *p, uint8_t field,
                      const char *s)
{
    size_t n = strlen(s);
    uint8_t len_buf[5];
    size_t  len_bytes = varint_put(len_buf, n);

    /* Remaining-bytes form, matching the decoder: the sum would wrap on a 32-bit
     * size_t and then compare as small enough */
    if (*p + 1 + len_bytes > cap || n > cap - *p - 1 - len_bytes) {
        return -1;
    }
    out[(*p)++] = (uint8_t)((field << 3) | 2);
    memcpy(out + *p, len_buf, len_bytes);
    *p += len_bytes;
    memcpy(out + *p, s, n);
    *p += n;
    return 0;
}

int cast_enc(uint8_t *out, size_t cap, const char *source, const char *dest,
             const char *ns, const char *payload)
{
    if (out == NULL || source == NULL || dest == NULL || ns == NULL ||
        payload == NULL || cap < 4) {
        return -1;
    }

    size_t p = 4; /* the length prefix is filled in once the body is sized */

    if (p + 2 > cap) {
        return -1;
    }
    out[p++] = 0x08; /* protocol_version */
    out[p++] = 0x00; /* CASTV2_1_0 */

    if (put_string(out, cap, &p, 2, source) != 0 ||
        put_string(out, cap, &p, 3, dest) != 0 ||
        put_string(out, cap, &p, 4, ns) != 0) {
        return -1;
    }

    if (p + 2 > cap) {
        return -1;
    }
    out[p++] = 0x28; /* payload_type */
    out[p++] = 0x00; /* STRING */

    if (put_string(out, cap, &p, 6, payload) != 0) {
        return -1;
    }

    size_t body = p - 4;
    out[0] = (uint8_t)(body >> 24);
    out[1] = (uint8_t)(body >> 16);
    out[2] = (uint8_t)(body >> 8);
    out[3] = (uint8_t)body;
    return (int)p;
}

int cast_frame_split(const uint8_t *buf, size_t len, const uint8_t **body,
                     size_t *body_len, size_t *frame_len)
{
    if (buf == NULL || body == NULL || body_len == NULL || frame_len == NULL) {
        return -1;
    }
    if (len < 4) {
        return 0;
    }
    size_t n = ((size_t)buf[0] << 24) | ((size_t)buf[1] << 16) |
               ((size_t)buf[2] << 8) | (size_t)buf[3];
    if (n == 0 || n > CAST_FRAME_MAX) {
        return -1;
    }
    /* Remaining-bytes form: 4 + n overflows on a 32-bit size_t for a hostile
     * length, and the sum would then compare as small enough. */
    if (n > len - 4) {
        return 0;
    }
    *body      = buf + 4;
    *body_len  = n;
    *frame_len = 4 + n;
    return 1;
}

/* Copies a length-delimited field out as a NUL-terminated string. */
static int take_string(const uint8_t *in, size_t len, size_t *p, char *out,
                       size_t cap)
{
    size_t n = 0, used = 0;
    if (varint_get(in + *p, len - *p, &n, &used) != 0) {
        return -1;
    }
    *p += used;
    if (n > len - *p) {
        return -1;
    }
    if (out != NULL) {
        if (n + 1 > cap) {
            return -1;
        }
        memcpy(out, in + *p, n);
        out[n] = '\0';
    }
    *p += n;
    return 0;
}

int cast_decode(const uint8_t *in, size_t len, char *ns, size_t ns_cap,
                char *payload, size_t payload_cap)
{
    if (in == NULL) {
        return -1;
    }
    if (ns != NULL && ns_cap > 0) {
        ns[0] = '\0';
    }
    if (payload != NULL && payload_cap > 0) {
        payload[0] = '\0';
    }

    size_t p = 0;
    while (p < len) {
        uint8_t key   = in[p++];
        uint8_t field = (uint8_t)(key >> 3);
        uint8_t wire  = (uint8_t)(key & 7);

        if (wire == 0) {
            size_t v = 0, used = 0;
            if (varint_get(in + p, len - p, &v, &used) != 0) {
                return -1;
            }
            p += used;
        } else if (wire == 2) {
            char  *dst     = NULL;
            size_t dst_cap = 0;
            if (field == 4) {
                dst     = ns;
                dst_cap = ns_cap;
            } else if (field == 6) {
                dst     = payload;
                dst_cap = payload_cap;
            }
            if (take_string(in, len, &p, dst, dst_cap) != 0) {
                return -1;
            }
        } else {
            /* Nothing in CastMessage uses the other wire types, and skipping
             * one blind would desynchronise the rest of the message. */
            return -1;
        }
    }
    return 0;
}
