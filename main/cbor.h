/* A small CBOR (RFC 8949) encoder: just what the reports need. */
#ifndef CBOR_H
#define CBOR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct cbor {
    uint8_t *buf;
    size_t len, cap;
    bool overflow; /* something did not fit */
};

void cbor_init(struct cbor *c, uint8_t *buf, size_t cap);
void cbor_uint(struct cbor *c, uint64_t v);
void cbor_int(struct cbor *c, int64_t v);
void cbor_text(struct cbor *c, const char *s);
void cbor_array(struct cbor *c, size_t n);
void cbor_map(struct cbor *c, size_t n);
void cbor_null(struct cbor *c);

#endif
