#include "kestrel/fcs.h"

uint16_t kl_fcs_update(uint16_t fcs, const uint8_t *data, size_t n)
{
    while (n--) {
        fcs ^= *data++;
        for (int bit = 0; bit < 8; bit++)
            fcs = (fcs & 1u) ? (uint16_t)((fcs >> 1) ^ 0x8408u) : (uint16_t)(fcs >> 1);
    }
    return fcs;
}

uint16_t kl_fcs_compute(const uint8_t *data, size_t n)
{
    return (uint16_t)~kl_fcs_update(KL_FCS_INIT, data, n);
}
