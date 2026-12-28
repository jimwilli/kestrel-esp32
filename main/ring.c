#include "ring.h"

#include <string.h>

#define SECT_MAGIC 0x3153524Bu /* "KRS1" */
#define REC_MAGIC 0x4B52u
#define ERASED16 0xFFFFu

static uint32_t align4(uint32_t n) { return (n + 3u) & ~3u; }

static uint32_t crc_update(uint32_t crc, const void *data, size_t n)
{
    const uint8_t *p = data;
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return crc;
}

uint32_t ring_crc32(const void *data, size_t n) { return ~crc_update(~0u, data, n); }

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static void put32(uint8_t *p, uint32_t v)
{
    put16(p, (uint16_t)v);
    put16(p + 2, (uint16_t)(v >> 16));
}
static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t get32(const uint8_t *p) { return get16(p) | (uint32_t)get16(p + 2) << 16; }

static uint32_t sect_addr(const struct ring *r, uint32_t seq) { return (seq % r->nsect) * RING_SECTOR; }

/* The sequence number in a sector's header, or 0 if it has none. */
static uint32_t sect_seq(const struct ring *r, uint32_t idx, int *err)
{
    uint8_t h[RING_SECTOR_HDR];
    if (r->f.read(r->f.ctx, idx * RING_SECTOR, h, sizeof h)) {
        *err = -1;
        return 0;
    }
    uint32_t seq = get32(h + 4);
    if (get32(h) != SECT_MAGIC || get32(h + 8) != ~seq || seq == 0 || seq % r->nsect != idx)
        return 0;
    return seq;
}

static int sect_start(struct ring *r, uint32_t seq)
{
    uint8_t h[RING_SECTOR_HDR];
    uint32_t a = sect_addr(r, seq);
    put32(h, SECT_MAGIC);
    put32(h + 4, seq);
    put32(h + 8, ~seq);
    put32(h + 12, 0xFFFFFFFFu);
    if (r->f.erase(r->f.ctx, a, RING_SECTOR) || r->f.write(r->f.ctx, a, h, sizeof h))
        return -1;
    return 0;
}

/*
 * Reads the record at p. Returns its padded length, 0 at the end of the
 * sector's records (erased flash, or a damaged record), or -1 on a flash
 * error. The record's CRC is checked; with topic/data set, it is copied there.
 */
static int rec_read(struct ring *r, struct ring_pos p, char *topic, uint8_t *data, size_t *len)
{
    uint8_t h[RING_REC_HDR];
    if (p.off + RING_REC_HDR > RING_SECTOR)
        return 0;
    uint32_t a = sect_addr(r, p.seq) + p.off;
    if (r->f.read(r->f.ctx, a, h, sizeof h))
        return -1;
    uint16_t magic = get16(h), total = get16(h + 2);
    uint8_t tl = h[8];
    uint16_t pl = get16(h + 10);
    if (magic == ERASED16 || magic != REC_MAGIC || total != RING_REC_HDR + tl + pl ||
        p.off + total > RING_SECTOR)
        return 0;
    uint32_t crc = crc_update(~0u, h + 8, 4);
    if (topic) {
        if (r->f.read(r->f.ctx, a + RING_REC_HDR, topic, tl) ||
            r->f.read(r->f.ctx, a + RING_REC_HDR + tl, data, pl))
            return -1;
        crc = ~crc_update(crc_update(crc, topic, tl), data, pl);
    } else {
        uint8_t b[64];
        for (uint32_t o = RING_REC_HDR; o < total;) {
            uint32_t n = total - o < sizeof b ? total - o : (uint32_t)sizeof b;
            if (r->f.read(r->f.ctx, a + o, b, n))
                return -1;
            crc = crc_update(crc, b, n);
            o += n;
        }
        crc = ~crc;
    }
    if (crc != get32(h + 4))
        return 0;
    if (topic) {
        topic[tl] = '\0';
        *len = pl;
    }
    return (int)align4(total);
}

/* Records of sector seq from offset off to its end. */
static uint32_t count_from(struct ring *r, uint32_t seq, uint32_t off)
{
    uint32_t n = 0;
    struct ring_pos p = {seq, off};
    int step;
    while ((step = rec_read(r, p, NULL, NULL, NULL)) > 0) {
        p.off += (uint32_t)step;
        n++;
    }
    return n;
}

int ring_open(struct ring *r, const struct ring_flash *f, const struct ring_pos *rd)
{
    int err = 0;
    uint32_t newest = 0;

    memset(r, 0, sizeof *r);
    r->f = *f;
    r->nsect = f->size / RING_SECTOR;
    if (r->nsect < 2)
        return -1;
    for (uint32_t i = 0; i < r->nsect; i++) {
        uint32_t s = sect_seq(r, i, &err);
        if (err)
            return -1;
        if (s > newest)
            newest = s;
    }
    if (!newest) { /* a new log */
        if (sect_start(r, 1))
            return -1;
        r->oldest_seq = 1;
        r->wr = r->rd = (struct ring_pos){1, RING_SECTOR_HDR};
        return 0;
    }

    /* Older sectors follow back from the newest while their numbers run on. */
    r->oldest_seq = newest;
    while (newest - r->oldest_seq + 1 < r->nsect && r->oldest_seq > 1 &&
           sect_seq(r, (r->oldest_seq - 1) % r->nsect, &err) == r->oldest_seq - 1)
        r->oldest_seq--;
    if (err)
        return -1;

    /* The end of the newest sector's records. */
    struct ring_pos p = {newest, RING_SECTOR_HDR};
    for (;;) {
        int step = rec_read(r, p, NULL, NULL, NULL);
        if (step < 0)
            return -1;
        if (step == 0)
            break;
        p.off += (uint32_t)step;
    }
    if (p.off + RING_REC_HDR <= RING_SECTOR) {
        /* Records end here. If the flash is not erased here, a record was cut off:
           write nothing more in this sector. */
        uint8_t m[2];
        if (r->f.read(r->f.ctx, sect_addr(r, newest) + p.off, m, 2))
            return -1;
        if (get16(m) != ERASED16)
            p.off = RING_SECTOR;
    }
    r->wr = p;

    r->rd = (struct ring_pos){r->oldest_seq, RING_SECTOR_HDR};
    if (rd && rd->seq >= r->oldest_seq && rd->seq <= r->wr.seq &&
        (rd->seq < r->wr.seq || rd->off <= r->wr.off))
        r->rd = (struct ring_pos){rd->seq, rd->off < RING_SECTOR_HDR ? RING_SECTOR_HDR : rd->off};
    return 0;
}

int ring_append(struct ring *r, const char *topic, const void *data, size_t len)
{
    size_t tl = strlen(topic);
    if (tl > RING_TOPIC_MAX || RING_REC_HDR + tl + len > RING_SECTOR - RING_SECTOR_HDR)
        return -2;
    uint32_t total = (uint32_t)(RING_REC_HDR + tl + len);

    if (r->wr.off + total > RING_SECTOR) {
        uint32_t seq = r->wr.seq + 1;
        if (seq - r->oldest_seq >= r->nsect) {
            /* Full: the oldest sector goes. */
            if (r->rd.seq == r->oldest_seq) {
                r->dropped += count_from(r, r->rd.seq, r->rd.off);
                r->rd = (struct ring_pos){r->oldest_seq + 1, RING_SECTOR_HDR};
                r->have_peek = false;
            }
            r->oldest_seq++;
        }
        if (sect_start(r, seq))
            return -1;
        r->wr = (struct ring_pos){seq, RING_SECTOR_HDR};
    }

    uint8_t h[RING_REC_HDR];
    put16(h, REC_MAGIC);
    put16(h + 2, (uint16_t)total);
    h[8] = (uint8_t)tl;
    h[9] = 0;
    put16(h + 10, (uint16_t)len);
    uint32_t crc = crc_update(~0u, h + 8, 4);
    put32(h + 4, ~crc_update(crc_update(crc, topic, tl), data, len));

    uint32_t a = sect_addr(r, r->wr.seq) + r->wr.off;
    int e = r->f.write(r->f.ctx, a, h, sizeof h);
    if (!e && tl)
        e = r->f.write(r->f.ctx, a + RING_REC_HDR, topic, tl);
    if (!e && len)
        e = r->f.write(r->f.ctx, a + RING_REC_HDR + tl, data, len);
    if (e) {
        r->wr.off = RING_SECTOR; /* the next record starts a new sector */
        return -1;
    }
    r->wr.off += align4(total);
    return 0;
}

int ring_peek(struct ring *r, char *topic, uint8_t *data, size_t *len)
{
    r->have_peek = false;
    for (;;) {
        if (r->rd.seq == r->wr.seq && r->rd.off >= r->wr.off)
            return 0;
        int step = rec_read(r, r->rd, topic, data, len);
        if (step < 0)
            return -1;
        if (step > 0) {
            r->peeked = (struct ring_pos){r->rd.seq, r->rd.off + (uint32_t)step};
            r->have_peek = true;
            return 1;
        }
        if (r->rd.seq == r->wr.seq)
            return 0; /* a damaged record in the sector being written */
        r->rd = (struct ring_pos){r->rd.seq + 1, RING_SECTOR_HDR};
    }
}

void ring_consume(struct ring *r)
{
    if (r->have_peek)
        r->rd = r->peeked;
    r->have_peek = false;
}

uint32_t ring_pending_bytes(const struct ring *r)
{
    if (r->rd.seq > r->wr.seq || (r->rd.seq == r->wr.seq && r->rd.off >= r->wr.off))
        return 0;
    return (r->wr.seq - r->rd.seq) * (RING_SECTOR - RING_SECTOR_HDR) + r->wr.off - r->rd.off;
}
