/*
 * 16-bit frame check sequence used by LiNK HDLC framing.
 *
 * This is the standard CRC-16 of PPP-style HDLC framing (RFC 1662,
 * "CRC-16/X-25"): reflected polynomial 0x8408, initial value 0xFFFF, the
 * result is complemented and sent least-significant byte first.
 */
#ifndef KESTREL_FCS_H
#define KESTREL_FCS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KL_FCS_INIT 0xFFFFu
/* Residue left after running the FCS over data plus its transmitted FCS. */
#define KL_FCS_GOOD 0xF0B8u

/* Continue an FCS computation over n bytes. Start with KL_FCS_INIT. */
uint16_t kl_fcs_update(uint16_t fcs, const uint8_t *data, size_t n);

/* FCS value to transmit for a buffer (already complemented). */
uint16_t kl_fcs_compute(const uint8_t *data, size_t n);

#ifdef __cplusplus
}
#endif

#endif
