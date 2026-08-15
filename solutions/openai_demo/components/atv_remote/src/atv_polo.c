#include "atv_polo.h"
#include "atv_proto.h"

#include <string.h>

/* OuterMessage scalar fields */
#define TAG_PROTOCOL_VERSION 0x08 /* field 1, varint */
#define TAG_STATUS           0x10 /* field 2, varint */

/* OuterMessage payloads, wire type 2. Fields above 15 need a two-byte tag. */
#define TAG_PAIRING_REQUEST     0x52 /* 10 */
#define TAG_PAIRING_REQUEST_ACK 0x5A /* 11 */
/* options 20 -> a2 01, configuration 30 -> f2 01, configuration_ack 31 -> fa 01,
 * secret 40 -> c2 02, secret_ack 41 -> ca 02 */

#define PROTOCOL_VERSION 2

/* Every outbound message opens with protocol_version and status. */
static size_t put_header(uint8_t *out)
{
    size_t o = 0;
    out[o++] = TAG_PROTOCOL_VERSION;
    o += atv_varint_put(out + o, PROTOCOL_VERSION);
    out[o++] = TAG_STATUS;
    o += atv_varint_put(out + o, POLO_STATUS_OK);
    return o;
}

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

/* Options.Encoding { type = HEXADECIMAL, symbol_length = 6 } */
static size_t put_encoding(uint8_t *out)
{
    size_t o = 0;
    out[o++] = 0x08; /* type */
    out[o++] = 3;    /* ENCODING_TYPE_HEXADECIMAL */
    out[o++] = 0x10; /* symbol_length */
    out[o++] = POLO_CODE_LEN;
    return o;
}

int polo_enc_pairing_request(uint8_t *out, size_t cap, const char *client_name)
{
    /* service_name is required and is always "atvremote" */
    static const char service[] = "atvremote";
    size_t sn = sizeof(service) - 1;
    size_t cn = strlen(client_name);

    if (cn > 64) {
        return -1;
    }

    uint8_t req[96];
    size_t  r = 0;
    req[r++] = 0x0A; /* service_name */
    r += atv_varint_put(req + r, (uint32_t)sn);
    memcpy(req + r, service, sn); r += sn;
    req[r++] = 0x12; /* client_name */
    r += atv_varint_put(req + r, (uint32_t)cn);
    memcpy(req + r, client_name, cn); r += cn;

    uint8_t msg[128];
    size_t  m = put_header(msg);
    msg[m++] = TAG_PAIRING_REQUEST;
    m += atv_varint_put(msg + m, (uint32_t)r);
    memcpy(msg + m, req, r); m += r;

    return frame(out, cap, msg, m);
}

int polo_enc_options(uint8_t *out, size_t cap)
{
    uint8_t enc[8];
    size_t  e = put_encoding(enc);

    uint8_t opt[16];
    size_t  o = 0;
    opt[o++] = 0x0A; /* input_encodings, repeated */
    o += atv_varint_put(opt + o, (uint32_t)e);
    memcpy(opt + o, enc, e); o += e;
    opt[o++] = 0x18; /* preferred_role, field 3 */
    opt[o++] = 1;    /* ROLE_TYPE_INPUT */

    uint8_t msg[32];
    size_t  m = put_header(msg);
    msg[m++] = 0xA2; /* options, field 20 */
    msg[m++] = 0x01;
    m += atv_varint_put(msg + m, (uint32_t)o);
    memcpy(msg + m, opt, o); m += o;

    return frame(out, cap, msg, m);
}

int polo_enc_configuration(uint8_t *out, size_t cap)
{
    uint8_t enc[8];
    size_t  e = put_encoding(enc);

    uint8_t cfg[16];
    size_t  c = 0;
    cfg[c++] = 0x0A; /* encoding */
    c += atv_varint_put(cfg + c, (uint32_t)e);
    memcpy(cfg + c, enc, e); c += e;
    /* client_role is field 2 here, where options used field 3 for
     * preferred_role. The two messages differ only in the outer tag and this
     * byte, so transposing them is easy and produces STATUS_BAD_CONFIGURATION. */
    cfg[c++] = 0x10;
    cfg[c++] = 1; /* ROLE_TYPE_INPUT */

    uint8_t msg[32];
    size_t  m = put_header(msg);
    msg[m++] = 0xF2; /* configuration, field 30 */
    msg[m++] = 0x01;
    m += atv_varint_put(msg + m, (uint32_t)c);
    memcpy(msg + m, cfg, c); m += c;

    return frame(out, cap, msg, m);
}

int polo_enc_secret(uint8_t *out, size_t cap, const uint8_t secret[POLO_SECRET_LEN])
{
    uint8_t sec[POLO_SECRET_LEN + 4];
    size_t  s = 0;
    sec[s++] = 0x0A; /* secret, bytes */
    s += atv_varint_put(sec + s, POLO_SECRET_LEN);
    memcpy(sec + s, secret, POLO_SECRET_LEN); s += POLO_SECRET_LEN;

    uint8_t msg[POLO_SECRET_LEN + 16];
    size_t  m = put_header(msg);
    msg[m++] = 0xC2; /* secret, field 40 */
    msg[m++] = 0x02;
    m += atv_varint_put(msg + m, (uint32_t)s);
    memcpy(msg + m, sec, s); m += s;

    return frame(out, cap, msg, m);
}

/* Skips one field of the given wire type. Returns bytes consumed, or -1. */
static int skip_field(const uint8_t *in, size_t len, uint32_t wire)
{
    uint32_t v;
    size_t   used;

    switch (wire) {
        case 0:
            return atv_varint_get(in, len, &v, &used) == 0 ? (int)used : -1;
        case 1:
            return len >= 8 ? 8 : -1;
        case 2:
            if (atv_varint_get(in, len, &v, &used) != 0) {
                return -1;
            }
            if (used > len || v > len - used) {
                return -1;
            }
            return (int)(used + v);
        case 5:
            return len >= 4 ? 4 : -1;
        default:
            return -1;
    }
}

int polo_decode(const uint8_t *in, size_t len, polo_msg_type_t *type, uint32_t *status)
{
    size_t p = 0;

    *type   = POLO_MSG_OTHER;
    *status = POLO_STATUS_OK;

    while (p < len) {
        uint32_t key;
        size_t   u;
        if (atv_varint_get(in + p, len - p, &key, &u) != 0) {
            return -1;
        }
        p += u;

        uint32_t field = key >> 3;
        uint32_t wire  = key & 7;

        if (field == 2 && wire == 0) {
            uint32_t v;
            if (atv_varint_get(in + p, len - p, &v, &u) != 0) {
                return -1;
            }
            *status = v;
            p += u;
            continue;
        }

        if (wire == 2) {
            uint32_t n;
            if (atv_varint_get(in + p, len - p, &n, &u) != 0) {
                return -1;
            }
            /* remaining-bytes form: p + u + n would wrap on a hostile length */
            if (u > len - p || n > len - p - u) {
                return -1;
            }
            switch (field) {
                case 11: *type = POLO_MSG_PAIRING_REQUEST_ACK; break;
                case 20: *type = POLO_MSG_OPTIONS;             break;
                case 31: *type = POLO_MSG_CONFIGURATION_ACK;   break;
                case 41: *type = POLO_MSG_SECRET_ACK;          break;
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
