#include "kestrel/link.h"

#include <string.h>

#include "kestrel/hdlc.h"

bool kl_packet_parse(const uint8_t *buf, size_t n, struct kl_packet *out)
{
    if (n < KL_PACKET_HEADER)
        return false;
    out->type = kl_get_le16(buf);
    out->size = kl_get_le16(buf + 2);
    if ((size_t)out->size > n - KL_PACKET_HEADER)
        return false;
    out->data = buf + KL_PACKET_HEADER;
    return true;
}

size_t kl_packet_build(uint16_t type, const uint8_t *data, size_t n,
                       uint8_t *out, size_t out_size)
{
    if (n > 0xFFFFu || out_size < KL_PACKET_HEADER + n)
        return 0;
    kl_put_le16(out, type);
    kl_put_le16(out + 2, (uint16_t)n);
    if (n)
        memcpy(out + KL_PACKET_HEADER, data, n);
    return KL_PACKET_HEADER + n;
}

size_t kl_command_build(uint16_t command, const uint8_t *params, size_t n,
                        uint8_t *out, size_t out_size)
{
    if (n > 0xFFFDu || out_size < KL_PACKET_HEADER + 2 + n)
        return 0;
    kl_put_le16(out, KL_PKT_COMMAND);
    kl_put_le16(out + 2, (uint16_t)(2 + n));
    kl_put_le16(out + 4, command);
    if (n)
        memcpy(out + 6, params, n);
    return KL_PACKET_HEADER + 2 + n;
}

size_t kl_ack_build(uint16_t command, uint8_t *out, size_t out_size)
{
    uint8_t code[2];

    kl_put_le16(code, command);
    return kl_packet_build(KL_PKT_ACK, code, sizeof code, out, out_size);
}

size_t kl_command_frame(uint16_t command, const uint8_t *params, size_t n,
                        uint8_t *out, size_t out_size)
{
    uint8_t pkt[KL_HDLC_MAX_DECODED];
    size_t len = kl_command_build(command, params, n, pkt, sizeof pkt - 2);

    return len ? kl_hdlc_encode(pkt, len, out, out_size) : 0;
}

size_t kl_ack_frame(uint16_t command, uint8_t *out, size_t out_size)
{
    uint8_t pkt[8];
    size_t len = kl_ack_build(command, pkt, sizeof pkt);

    return len ? kl_hdlc_encode(pkt, len, out, out_size) : 0;
}

bool kl_packet_command(const struct kl_packet *p, uint16_t *command)
{
    if (p->size < 2)
        return false;
    *command = kl_get_le16(p->data);
    return true;
}

bool kl_packet_nack_reason(const struct kl_packet *p, uint16_t *reason)
{
    if (p->type != KL_PKT_NACK || p->size < 4)
        return false;
    *reason = kl_get_le16(p->data + 2);
    return true;
}

const char *kl_packet_type_name(uint16_t type)
{
    switch (type) {
    case KL_PKT_COMMAND: return "command";
    case KL_PKT_METADATA_START: return "metadata-start";
    case KL_PKT_METADATA: return "metadata";
    case KL_PKT_DATA: return "data";
    case KL_PKT_ACK: return "ack";
    case KL_PKT_NACK: return "nack";
    default: return "unknown";
    }
}

const char *kl_nack_reason_name(uint16_t reason)
{
    switch (reason) {
    case KL_NACK_BAD_CHECKSUM: return "bad checksum, resend";
    case KL_NACK_SHORT_PACKET: return "short packet";
    case KL_NACK_PACKET_TIMEOUT: return "packet timeout";
    case KL_NACK_BAD_COMMAND: return "unsupported command";
    case KL_NACK_UNEXPECTED_TYPE: return "unexpected packet type";
    case KL_NACK_INVALID_SEQUENCE: return "invalid packet sequence";
    case KL_NACK_FEATURE_NOT_PRESENT: return "feature not present";
    case KL_NACK_BAD_DATA: return "bad data";
    case KL_NACK_DATA_NOT_AVAILABLE: return "data not available";
    case KL_NACK_FEATURE_NOT_AVAILABLE: return "feature not available";
    case KL_NACK_UNSPECIFIED: return "unspecified error";
    case KL_NACK_INVALID_ADV_DATA: return "invalid advertising data";
    case KL_NACK_BUSY: return "busy";
    case KL_NACK_INVALID_STATE: return "invalid state";
    default: return "unknown reason";
    }
}

const char *kl_command_name(uint16_t command)
{
    switch (command) {
    case KL_CMD_GET_SERIAL: return "get-serial";
    case KL_CMD_GET_MODEL: return "get-model";
    case KL_CMD_GET_FIRMWARE: return "get-firmware";
    case KL_CMD_GET_HARDWARE: return "get-hardware";
    case KL_CMD_GET_NAME: return "get-name";
    case KL_CMD_SET_NAME: return "set-name";
    case KL_CMD_GET_TIME: return "get-time";
    case KL_CMD_SET_TIME: return "set-time";
    case KL_CMD_END_OF_DATA: return "end-of-data";
    case KL_CMD_GET_BATTERY: return "get-battery";
    case KL_CMD_NONE: return "none";
    default: return NULL;
    }
}
