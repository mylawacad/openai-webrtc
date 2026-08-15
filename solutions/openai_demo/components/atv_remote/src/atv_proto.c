#include "atv_proto.h"
#include <string.h>

/* wire type 2 (length-delimited) tags, precomputed as varints */
#define TAG_CONFIGURE   0x0A /* field 1  */
#define TAG_SET_ACTIVE  0x12 /* field 2  */
#define TAG_ERROR       0x1A /* field 3  */
#define TAG_PING_REQ    0x42 /* field 8  */
#define TAG_PING_RESP   0x4A /* field 9  */
#define TAG_KEY_INJECT  0x52 /* field 10 */
/* field 40 -> (40<<3)|2 = 322 -> C2 02 ; field 90 -> 722 -> D2 05 */

size_t atv_varint_put(uint8_t *out, uint32_t v)
{
    size_t n = 0;
    while (v >= 0x80) {
        out[n++] = (uint8_t)(v | 0x80);
        v >>= 7;
    }
    out[n++] = (uint8_t)v;
    return n;
}

int atv_varint_get(const uint8_t *in, size_t len, uint32_t *val, size_t *consumed)
{
    uint32_t v = 0;
    size_t   i = 0;
    int      shift = 0;

    while (i < len && i < 5) {
        uint8_t b = in[i++];
        v |= (uint32_t)(b & 0x7F) << shift;
        if ((b & 0x80) == 0) {
            *val = v;
            *consumed = i;
            return 0;
        }
        shift += 7;
    }
    return -1; /* truncated or absurdly long */
}

/* Builds a framed message from an already-serialized RemoteMessage body. */
static int frame(uint8_t *out, size_t cap, const uint8_t *body, size_t body_len)
{
    uint8_t pfx[5];
    size_t  pn = atv_varint_put(pfx, (uint32_t)body_len);

    if (pn + body_len > cap) {
        return -1;
    }
    memcpy(out, pfx, pn);
    memcpy(out + pn, body, body_len);
    return (int)(pn + body_len);
}

/* --- encoders --- */

int atv_enc_configure(uint8_t *out, size_t cap, const char *pkg, const char *ver)
{
    uint8_t dev[128];
    size_t  d = 0;
    size_t  pkg_len = strlen(pkg);
    size_t  ver_len = strlen(ver);

    if (pkg_len > 40 || ver_len > 40) {
        return -1;
    }

    /* RemoteDeviceInfo */
    dev[d++] = 0x18;                       /* field 3 unknown1, varint */
    d += atv_varint_put(dev + d, 1);
    dev[d++] = 0x22;                       /* field 4 unknown2, string "1" */
    d += atv_varint_put(dev + d, 1);
    dev[d++] = '1';
    dev[d++] = 0x2A;                       /* field 5 package_name */
    d += atv_varint_put(dev + d, (uint32_t)pkg_len);
    memcpy(dev + d, pkg, pkg_len); d += pkg_len;
    dev[d++] = 0x32;                       /* field 6 app_version */
    d += atv_varint_put(dev + d, (uint32_t)ver_len);
    memcpy(dev + d, ver, ver_len); d += ver_len;

    /* RemoteConfigure */
    uint8_t cfg[160];
    size_t  c = 0;
    cfg[c++] = 0x08;                       /* field 1 code1 */
    c += atv_varint_put(cfg + c, ATV_FEATURES);
    cfg[c++] = 0x12;                       /* field 2 device_info */
    c += atv_varint_put(cfg + c, (uint32_t)d);
    memcpy(cfg + c, dev, d); c += d;

    /* RemoteMessage */
    uint8_t msg[176];
    size_t  m = 0;
    msg[m++] = TAG_CONFIGURE;
    m += atv_varint_put(msg + m, (uint32_t)c);
    memcpy(msg + m, cfg, c); m += c;

    return frame(out, cap, msg, m);
}

int atv_enc_set_active(uint8_t *out, size_t cap)
{
    uint8_t inner[8];
    size_t  i = 0;
    inner[i++] = 0x08;                     /* field 1 active */
    i += atv_varint_put(inner + i, ATV_FEATURES);

    uint8_t msg[16];
    size_t  m = 0;
    msg[m++] = TAG_SET_ACTIVE;
    m += atv_varint_put(msg + m, (uint32_t)i);
    memcpy(msg + m, inner, i); m += i;

    return frame(out, cap, msg, m);
}

int atv_enc_ping_response(uint8_t *out, size_t cap, uint32_t val1)
{
    uint8_t inner[8];
    size_t  i = 0;
    inner[i++] = 0x08;                     /* field 1 val1 */
    i += atv_varint_put(inner + i, val1);

    uint8_t msg[16];
    size_t  m = 0;
    msg[m++] = TAG_PING_RESP;
    m += atv_varint_put(msg + m, (uint32_t)i);
    memcpy(msg + m, inner, i); m += i;

    return frame(out, cap, msg, m);
}

int atv_enc_key(uint8_t *out, size_t cap, uint32_t keycode, uint32_t direction)
{
    uint8_t inner[12];
    size_t  i = 0;
    inner[i++] = 0x08;                     /* field 1 key_code */
    i += atv_varint_put(inner + i, keycode);
    inner[i++] = 0x10;                     /* field 2 direction */
    i += atv_varint_put(inner + i, direction);

    uint8_t msg[20];
    size_t  m = 0;
    msg[m++] = TAG_KEY_INJECT;
    m += atv_varint_put(msg + m, (uint32_t)i);
    memcpy(msg + m, inner, i); m += i;

    return frame(out, cap, msg, m);
}

int atv_enc_launch(uint8_t *out, size_t cap, const char *app_link)
{
    size_t n = strlen(app_link);
    if (n > 400) {
        return -1;
    }

    /* RemoteAppLinkLaunchRequest { field 1 app_link } */
    uint8_t inner[408];
    size_t  i = 0;
    inner[i++] = 0x0A;
    i += atv_varint_put(inner + i, (uint32_t)n);
    memcpy(inner + i, app_link, n); i += n;

    /* RemoteMessage field 90 -> tag varint D2 05 */
    uint8_t msg[416];
    size_t  m = 0;
    msg[m++] = 0xD2;
    msg[m++] = 0x05;
    m += atv_varint_put(msg + m, (uint32_t)i);
    memcpy(msg + m, inner, i); m += i;

    return frame(out, cap, msg, m);
}

/* --- decode --- */

int atv_frame_split(const uint8_t *buf, size_t len,
                    const uint8_t **body, size_t *body_len, size_t *frame_len)
{
    uint32_t n;
    size_t   used;

    if (len == 0) {
        return 0;
    }
    if (atv_varint_get(buf, len, &n, &used) != 0) {
        /* not enough bytes yet for the prefix itself */
        return len < 5 ? 0 : -1;
    }
    if (n > 64 * 1024) {
        return -1;
    }
    if (len < used + n) {
        return 0;
    }
    *body      = buf + used;
    *body_len  = n;
    *frame_len = used + n;
    return 1;
}

/* Skips one field of the given wire type. Returns bytes consumed or -1. */
static int skip_field(const uint8_t *in, size_t len, uint32_t wire)
{
    uint32_t v;
    size_t   used;

    switch (wire) {
        case 0: /* varint */
            return atv_varint_get(in, len, &v, &used) == 0 ? (int)used : -1;
        case 1: /* 64-bit */
            return len >= 8 ? 8 : -1;
        case 2: /* length-delimited */
            if (atv_varint_get(in, len, &v, &used) != 0) {
                return -1;
            }
            /* remaining-bytes form, so a hostile v cannot wrap used + v */
            if (used > len || v > len - used) {
                return -1;
            }
            return (int)(used + v);
        case 5: /* 32-bit */
            return len >= 4 ? 4 : -1;
        default:
            return -1;
    }
}

/* Pulls field 1 (varint) out of a submessage; 0 if absent. */
static uint32_t submsg_field1_varint(const uint8_t *in, size_t len)
{
    size_t p = 0;
    while (p < len) {
        uint32_t key, used;
        size_t   u;
        if (atv_varint_get(in + p, len - p, &key, &u) != 0) {
            break;
        }
        p += u;
        uint32_t field = key >> 3;
        uint32_t wire  = key & 7;
        if (field == 1 && wire == 0) {
            uint32_t v;
            if (atv_varint_get(in + p, len - p, &v, &u) == 0) {
                return v;
            }
            break;
        }
        int s = skip_field(in + p, len - p, wire);
        if (s < 0) {
            break;
        }
        p += (size_t)s;
        (void)used;
    }
    return 0;
}

int atv_decode(const uint8_t *in, size_t len, atv_msg_type_t *type, uint32_t *val)
{
    size_t p = 0;

    *type = ATV_MSG_OTHER;
    *val  = 0;

    while (p < len) {
        uint32_t key;
        size_t   u;
        if (atv_varint_get(in + p, len - p, &key, &u) != 0) {
            return -1;
        }
        p += u;

        uint32_t field = key >> 3;
        uint32_t wire  = key & 7;

        if (wire == 2) {
            uint32_t n;
            if (atv_varint_get(in + p, len - p, &n, &u) != 0) {
                return -1;
            }
            /* Compare against the REMAINING bytes rather than adding to p.
             * `p + u + n` overflows on 32-bit size_t for a hostile n near
             * UINT32_MAX, passes the check, and then n is used as a length. */
            if (u > len - p || n > len - p - u) {
                return -1;
            }
            const uint8_t *sub = in + p + u;

            switch (field) {
                case 1:  *type = ATV_MSG_CONFIGURE;  return 0;
                case 2:  *type = ATV_MSG_SET_ACTIVE; return 0;
                case 3:  *type = ATV_MSG_ERROR;      return 0;
                case 8:  *type = ATV_MSG_PING_REQ;
                         *val  = submsg_field1_varint(sub, n);
                         return 0;
                case 40: *type = ATV_MSG_START;
                         *val  = submsg_field1_varint(sub, n);
                         return 0;
                default: break;
            }
            p += u + n;
            continue;
        }

        int s = skip_field(in + p, len - p, wire);
        if (s < 0) {
            return -1;
        }
        p += (size_t)s;
    }
    return 0;
}
