/*
 * Telemetry kept in the "cache" flash partition until the broker has it,
 * so readings taken without a network (or before a restart) are sent later.
 */
#ifndef CACHE_H
#define CACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ring.h"

/* Opens the cache partition. Returns false if there is none. */
bool cache_init(void);
bool cache_available(void);

/* Keeps a message. Returns false if it could not be kept. */
bool cache_put(const char *topic, const uint8_t *data, size_t len);

/* The oldest message not yet sent: topic RING_TOPIC_MAX + 1 bytes, data
 * RING_DATA_MAX. Returns true with one. */
bool cache_peek(char *topic, uint8_t *data, size_t *len);

/* The message cache_peek returned has been sent. */
void cache_consume(void);

/* Saves how far sending has got (done now and then by cache_consume). */
void cache_save(void);

struct cache_stats {
    uint32_t size;     /* bytes of flash */
    uint32_t pending;  /* bytes waiting to be sent, about */
    uint32_t dropped;  /* unsent messages erased since start for lack of room */
};
void cache_get_stats(struct cache_stats *s);

#endif
