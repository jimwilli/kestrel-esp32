#include "kestrel/hdlc.h"

#include "kestrel/fcs.h"

static bool put_escaped(uint8_t b, uint8_t *out, size_t out_size, size_t *pos)
{
    if (b == KL_HDLC_FLAG || b == KL_HDLC_ESC) {
        if (*pos + 2 > out_size)
            return false;
        out[(*pos)++] = KL_HDLC_ESC;
        out[(*pos)++] = (uint8_t)(b ^ KL_HDLC_XOR);
    } else {
        if (*pos + 1 > out_size)
            return false;
        out[(*pos)++] = b;
    }
    return true;
}

size_t kl_hdlc_encode(const uint8_t *payload, size_t n, uint8_t *out, size_t out_size)
{
    size_t pos = 0;
    uint16_t fcs = kl_fcs_compute(payload, n);

    if (out_size < 1)
        return 0;
    out[pos++] = KL_HDLC_FLAG;
    for (size_t i = 0; i < n; i++)
        if (!put_escaped(payload[i], out, out_size, &pos))
            return 0;
    if (!put_escaped((uint8_t)(fcs & 0xFFu), out, out_size, &pos) ||
        !put_escaped((uint8_t)(fcs >> 8), out, out_size, &pos))
        return 0;
    if (pos + 1 > out_size)
        return 0;
    out[pos++] = KL_HDLC_FLAG;
    return pos;
}

void kl_hdlc_decoder_init(struct kl_hdlc_decoder *d)
{
    d->len = 0;
    d->escape = false;
    d->overflow = false;
    d->frames_ok = 0;
    d->frames_bad_fcs = 0;
    d->frames_overflow = 0;
}

static bool all_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (p[i])
            return false;
    return true;
}

static void end_candidate(struct kl_hdlc_decoder *d, kl_hdlc_frame_cb cb, void *ctx)
{
    if (d->overflow) {
        d->frames_overflow++;
    } else if (d->len >= 3) {
        if (kl_fcs_update(KL_FCS_INIT, d->buf, d->len) == KL_FCS_GOOD) {
            d->frames_ok++;
            if (cb)
                cb(ctx, d->buf, d->len - 2);
        } else if (!all_zero(d->buf, d->len)) {
            d->frames_bad_fcs++;
        }
    }
    d->len = 0;
    d->escape = false;
    d->overflow = false;
}

void kl_hdlc_feed(struct kl_hdlc_decoder *d, const uint8_t *data, size_t n,
                  kl_hdlc_frame_cb cb, void *ctx)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t b = data[i];

        if (b == KL_HDLC_FLAG) {
            end_candidate(d, cb, ctx);
            continue;
        }
        if (b == KL_HDLC_ESC) {
            d->escape = true;
            continue;
        }
        if (d->escape) {
            b ^= KL_HDLC_XOR;
            d->escape = false;
        }
        if (d->len < sizeof d->buf)
            d->buf[d->len++] = b;
        else
            d->overflow = true;
    }
}
