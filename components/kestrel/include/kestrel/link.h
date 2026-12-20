/*
 * LiNK packet layer: packets carried inside HDLC frames.
 *
 * Packet: type (u16 LE), data size (u16 LE), data[size].
 *   Command: data = command code (u16 LE) + parameters
 *   Ack:     data = command code being acknowledged (0xFFFF if none)
 *   Nack:    data = command code (u16), reason (u16), optional info
 *   Data:    data = raw payload (e.g. the reply to a "get" command)
 */
#ifndef KESTREL_LINK_H
#define KESTREL_LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KL_PACKET_HEADER 4u

enum kl_packet_type {
    KL_PKT_COMMAND = 0,
    KL_PKT_METADATA_START = 1,
    KL_PKT_METADATA = 2,
    KL_PKT_DATA = 3,
    KL_PKT_ACK = 4,
    KL_PKT_NACK = 5,
};

enum kl_nack_reason {
    KL_NACK_BAD_CHECKSUM = 0,
    KL_NACK_SHORT_PACKET = 1,
    KL_NACK_PACKET_TIMEOUT = 2,
    KL_NACK_BAD_COMMAND = 3,
    KL_NACK_UNEXPECTED_TYPE = 4,
    KL_NACK_INVALID_SEQUENCE = 6,
    KL_NACK_FEATURE_NOT_PRESENT = 10,
    KL_NACK_BAD_DATA = 11,
    KL_NACK_DATA_NOT_AVAILABLE = 12,
    KL_NACK_FEATURE_NOT_AVAILABLE = 13,
    KL_NACK_UNSPECIFIED = 14,
    KL_NACK_INVALID_ADV_DATA = 15,
    KL_NACK_BUSY = 16,
    KL_NACK_INVALID_STATE = 17,
};

/* Commands used by this project. Others can be sent by number. */
enum kl_command {
    KL_CMD_GET_SERIAL = 6,
    KL_CMD_GET_MODEL = 7,
    KL_CMD_GET_FIRMWARE = 8,
    KL_CMD_GET_HARDWARE = 9,
    KL_CMD_GET_NAME = 10,
    KL_CMD_SET_NAME = 11,
    KL_CMD_GET_TIME = 14,
    KL_CMD_SET_TIME = 15,
    KL_CMD_END_OF_DATA = 18,
    KL_CMD_GET_BATTERY = 20,
    KL_CMD_NONE = 0xFFFF,
};

struct kl_packet {
    uint16_t type;
    uint16_t size;       /* size of data */
    const uint8_t *data; /* points into the buffer given to kl_packet_parse */
};

static inline uint16_t kl_get_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static inline void kl_put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

/*
 * Parse a decoded frame payload. Accepts trailing bytes beyond the declared
 * size (block padding). Returns false if the buffer is too short.
 */
bool kl_packet_parse(const uint8_t *buf, size_t n, struct kl_packet *out);

/* Build a packet. Returns its length, or 0 if out is too small. */
size_t kl_packet_build(uint16_t type, const uint8_t *data, size_t n,
                       uint8_t *out, size_t out_size);

/* Build a command packet (code + params). Returns length or 0. */
size_t kl_command_build(uint16_t command, const uint8_t *params, size_t n,
                        uint8_t *out, size_t out_size);

/* Build an Ack packet for a command (KL_CMD_NONE for data packets). */
size_t kl_ack_build(uint16_t command, uint8_t *out, size_t out_size);

/* Build a command packet and wrap it in an HDLC frame. Returns length or 0. */
size_t kl_command_frame(uint16_t command, const uint8_t *params, size_t n,
                        uint8_t *out, size_t out_size);

/* Build an Ack packet and wrap it in an HDLC frame. Returns length or 0. */
size_t kl_ack_frame(uint16_t command, uint8_t *out, size_t out_size);

/* Fields of Ack/Nack/Command packets. Return false if too short. */
bool kl_packet_command(const struct kl_packet *p, uint16_t *command);
bool kl_packet_nack_reason(const struct kl_packet *p, uint16_t *reason);

const char *kl_packet_type_name(uint16_t type);
const char *kl_nack_reason_name(uint16_t reason);
const char *kl_command_name(uint16_t command);

#ifdef __cplusplus
}
#endif

#endif
