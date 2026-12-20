/*
 * HDLC-style byte framing for LiNK packets.
 *
 * A frame is: 0x7E, payload + FCS (LSB first) with 0x7E/0x7D escaped as
 * 0x7D followed by (byte ^ 0x20), 0x7E.
 *
 * The decoder treats every 0x7E as a delimiter and checks each run of bytes
 * between two delimiters as a candidate frame, keeping only those whose FCS
 * is good. That makes it resynchronise by itself and ignore the zero padding
 * that BLE transports add after the closing flag of a frame.
 */
#ifndef KESTREL_HDLC_H
#define KESTREL_HDLC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KL_HDLC_FLAG 0x7Eu
#define KL_HDLC_ESC 0x7Du
#define KL_HDLC_XOR 0x20u

/* Largest decoded frame (payload + FCS) the decoder will hold. */
#ifndef KL_HDLC_MAX_DECODED
#define KL_HDLC_MAX_DECODED 512
#endif

/* Worst-case encoded size of a payload of n bytes. */
#define KL_HDLC_ENCODED_MAX(n) (2u + 2u * ((size_t)(n) + 2u))

/*
 * Encode a payload into a complete frame. Returns the number of bytes
 * written to out, or 0 if out is too small.
 */
size_t kl_hdlc_encode(const uint8_t *payload, size_t n, uint8_t *out, size_t out_size);

typedef void (*kl_hdlc_frame_cb)(void *ctx, const uint8_t *payload, size_t n);

struct kl_hdlc_decoder {
    uint8_t buf[KL_HDLC_MAX_DECODED];
    size_t len;
    bool escape;
    bool overflow;
    /* Statistics, for diagnostics. */
    uint32_t frames_ok;
    uint32_t frames_bad_fcs; /* candidates with a bad FCS (padding excluded) */
    uint32_t frames_overflow;
};

void kl_hdlc_decoder_init(struct kl_hdlc_decoder *d);

/*
 * Feed received bytes. cb is called once per good frame, with the payload
 * (FCS removed). The payload pointer is valid only during the callback.
 */
void kl_hdlc_feed(struct kl_hdlc_decoder *d, const uint8_t *data, size_t n,
                  kl_hdlc_frame_cb cb, void *ctx);

#ifdef __cplusplus
}
#endif

#endif
