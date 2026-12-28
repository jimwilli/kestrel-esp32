/*
 * A log of messages (topic and payload) in a flash partition, used as a
 * ring: new messages are appended, the oldest unsent one is read first, and
 * when the partition is full the oldest sector is erased to make room.
 *
 * Plain C over three flash functions, so it can be tested on a computer.
 *
 * Layout: the partition is a row of 4 KB sectors. A sector in use starts
 * with a header (magic, sequence number); sequence numbers go up by one
 * from sector to sector around the ring. Records follow, 4-byte aligned,
 * never crossing a sector: magic, length, CRC-32, topic length, payload
 * length, topic, payload. Erased flash (0xFF) ends a sector's records; a
 * record with a bad CRC (cut off by a power loss) ends them too.
 */
#ifndef RING_H
#define RING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RING_SECTOR 4096u
#define RING_SECTOR_HDR 16u
#define RING_REC_HDR 12u
#define RING_TOPIC_MAX 255u
/* The largest topic plus payload that fits in one sector. */
#define RING_DATA_MAX (RING_SECTOR - RING_SECTOR_HDR - RING_REC_HDR)

struct ring_flash {
    /* Each returns 0 on success. Offsets are from the start of the partition. */
    int (*read)(void *ctx, uint32_t off, void *buf, size_t n);
    int (*write)(void *ctx, uint32_t off, const void *buf, size_t n);
    int (*erase)(void *ctx, uint32_t off, size_t n); /* whole sectors */
    void *ctx;
    uint32_t size; /* bytes; whole sectors, at least two */
};

/* A place in the log: a sector's sequence number and an offset in it. */
struct ring_pos {
    uint32_t seq;
    uint32_t off;
};

struct ring {
    struct ring_flash f;
    uint32_t nsect;
    uint32_t oldest_seq;      /* oldest sector still holding records */
    struct ring_pos wr;       /* where the next record goes */
    struct ring_pos rd;       /* the oldest record not yet sent */
    struct ring_pos peeked;   /* after the record ring_peek returned */
    bool have_peek;
    uint32_t dropped;         /* unsent records erased to make room */
};

/*
 * Finds the log in the partition. rd is where sending stopped (saved by the
 * caller), or NULL to start with the oldest record kept. Returns 0, or -1 if
 * the flash could not be read.
 */
int ring_open(struct ring *r, const struct ring_flash *f, const struct ring_pos *rd);

/* Appends a record. Returns 0, -1 on a flash error, or -2 if it is too big. */
int ring_append(struct ring *r, const char *topic, const void *data, size_t len);

/*
 * The oldest unsent record. topic gets at least RING_TOPIC_MAX + 1 bytes,
 * data at least RING_DATA_MAX. Returns 1 with the record, 0 if none is
 * left, or -1 on a flash error.
 */
int ring_peek(struct ring *r, char *topic, uint8_t *data, size_t *len);

/* Marks the record ring_peek returned as sent. */
void ring_consume(struct ring *r);

/* Bytes of the log not yet sent (an estimate: includes headers and padding). */
uint32_t ring_pending_bytes(const struct ring *r);

uint32_t ring_crc32(const void *data, size_t n);

#endif
