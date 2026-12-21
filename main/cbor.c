#include "cbor.h"

#include <string.h>

void cbor_init(struct cbor *c, uint8_t *buf, size_t cap)
{
    c->buf = buf;
    c->cap = cap;
    c->len = 0;
    c->overflow = false;
}

static void put(struct cbor *c, const void *p, size_t n)
{
    if (c->len + n > c->cap) {
        c->overflow = true;
        return;
    }
    memcpy(c->buf + c->len, p, n);
    c->len += n;
}

/* Initial byte with major type mt and argument v, shortest form. */
static void head(struct cbor *c, uint8_t mt, uint64_t v)
{
    uint8_t b[9];
    size_t n;

    mt <<= 5;
    if (v < 24) {
        b[0] = mt | (uint8_t)v;
        n = 1;
    } else if (v <= 0xFF) {
        b[0] = mt | 24;
        b[1] = (uint8_t)v;
        n = 2;
    } else if (v <= 0xFFFF) {
        b[0] = mt | 25;
        b[1] = (uint8_t)(v >> 8);
        b[2] = (uint8_t)v;
        n = 3;
    } else if (v <= 0xFFFFFFFFu) {
        b[0] = mt | 26;
        for (int i = 0; i < 4; i++)
            b[1 + i] = (uint8_t)(v >> (24 - 8 * i));
        n = 5;
    } else {
        b[0] = mt | 27;
        for (int i = 0; i < 8; i++)
            b[1 + i] = (uint8_t)(v >> (56 - 8 * i));
        n = 9;
    }
    put(c, b, n);
}

void cbor_uint(struct cbor *c, uint64_t v) { head(c, 0, v); }

void cbor_int(struct cbor *c, int64_t v)
{
    if (v >= 0)
        head(c, 0, (uint64_t)v);
    else
        head(c, 1, (uint64_t)(-1 - v));
}

void cbor_text(struct cbor *c, const char *s)
{
    size_t n = strlen(s);
    head(c, 3, n);
    put(c, s, n);
}

void cbor_array(struct cbor *c, size_t n) { head(c, 4, n); }
void cbor_map(struct cbor *c, size_t n) { head(c, 5, n); }

void cbor_null(struct cbor *c)
{
    uint8_t b = 0xF6;
    put(c, &b, 1);
}
