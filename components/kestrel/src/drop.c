#include "kestrel/drop.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "kestrel/link.h"

static const char drop_uuid_suffix[] = "-cc25-497d-9854-9b6c02c77054";

void kl_drop_uuid(uint16_t id, char out[37])
{
    snprintf(out, 37, "1263%04x%s", id, drop_uuid_suffix);
}

bool kl_drop_uuid_id(const char *uuid, uint16_t *id)
{
    unsigned v = 0;

    if (strlen(uuid) != 36 || strncmp(uuid, "1263", 4) != 0 ||
        strcasecmp(uuid + 8, drop_uuid_suffix) != 0)
        return false;
    for (int i = 4; i < 8; i++) {
        int c = tolower((unsigned char)uuid[i]);

        if (!isxdigit(c))
            return false;
        v = v * 16 + (unsigned)(isdigit(c) ? c - '0' : c - 'a' + 10);
    }
    *id = (uint16_t)v;
    return true;
}

const char *kl_drop_model_name(uint16_t code)
{
    switch (code) {
    case 550: return "DROP 1";
    case 551: return "DROP 2";
    case 552: return "DROP 3";
    case 553: return "DROP 3 Fire";
    case 554: return "DROP 2 Ag";
    case 555: return "DROP 1 Probe";
    default: return NULL;
    }
}

/*
 * Scaling of each measurement. The device's own presentation-format
 * descriptors are not reliable for every characteristic (on a DROP 3 with
 * profile 1.25 the density altitude descriptor claims 0.01 m steps, but the
 * value is in 0.1 m steps), so known characteristics are decoded from this
 * table.
 *
 * Checked against a DROP 3 (profile 1.25): dry bulb, relative humidity, heat
 * stress index, dew point, station pressure, density altitude. The others are
 * not present on that model and follow the protocol description.
 */
static const struct kl_meas_def meas_defs[] = {
    {0x0001, "dry_bulb", "Temperature", KL_Q_TEMPERATURE, true, 100},
    {0x0002, "relative_humidity", "Relative humidity", KL_Q_PERCENT, false, 100},
    {0x0003, "heat_index", "Heat stress index", KL_Q_TEMPERATURE, true, 100},
    {0x0004, "dew_point", "Dew point", KL_Q_TEMPERATURE, true, 100},
    {0x0005, "wet_bulb", "Wet bulb temperature", KL_Q_TEMPERATURE, true, 100},
    {0x0006, "delta_t", "Delta T", KL_Q_TEMP_DIFF, true, 100},
    {0x0007, "station_pressure", "Station pressure", KL_Q_PRESSURE, false, 10},
    {0x0008, "barometric_pressure", "Barometric pressure", KL_Q_PRESSURE, false, 10},
    {0x0009, "pressure_trend", "Pressure trend", KL_Q_PRESSURE, true, 10},
    {0x000A, "density_altitude", "Density altitude", KL_Q_ALTITUDE, true, 10},
    {0x000B, "humidity_ratio", "Humidity ratio", KL_Q_MIX_RATIO, false, 100},
    {0x000C, "moisture_content", "Moisture content", KL_Q_MIX_RATIO, false, 100},
    {0x000D, "relative_air_density", "Relative air density", KL_Q_PERCENT, false, 100},
    {0x000E, "thi_nrc", "Temperature humidity index (NRC)", KL_Q_INDEX, true, 100},
    {0x000F, "thi_yousef", "Temperature humidity index (Yousef)", KL_Q_INDEX, true, 100},
};

const struct kl_meas_def *kl_drop_meas_def(uint16_t id)
{
    for (size_t i = 0; i < sizeof meas_defs / sizeof meas_defs[0]; i++)
        if (meas_defs[i].id == id)
            return &meas_defs[i];
    return NULL;
}

const struct kl_meas_def *kl_drop_meas_def_at(size_t index)
{
    return index < sizeof meas_defs / sizeof meas_defs[0] ? &meas_defs[index] : NULL;
}

bool kl_pformat_parse(const uint8_t *b, size_t n, struct kl_pformat *out)
{
    if (n < 4)
        return false;
    out->format = b[0];
    out->exponent = (int8_t)b[1];
    out->unit = kl_get_le16(b + 2);
    return true;
}

/* Little-endian integer of 1..4 bytes, sign-extended if requested. */
static double int_le(const uint8_t *p, size_t n, bool is_signed)
{
    uint32_t u = 0;

    for (size_t i = 0; i < n; i++)
        u |= (uint32_t)p[i] << (8 * i);
    if (is_signed && n < 4 && (u & (1u << (8 * n - 1))))
        u |= ~0u << (8 * n);
    return is_signed ? (double)(int32_t)u : (double)u;
}

static bool pformat_signed(uint8_t format, bool *is_signed)
{
    switch (format) {
    case 0x04: case 0x06: case 0x07: case 0x08: /* uint8/16/24/32 */
        *is_signed = false;
        return true;
    case 0x0C: case 0x0E: case 0x0F: case 0x10: /* sint8/16/24/32 */
        *is_signed = true;
        return true;
    default:
        return false;
    }
}

static double pow10i(int e)
{
    double r = 1.0;

    for (; e > 0; e--)
        r *= 10.0;
    for (; e < 0; e++)
        r /= 10.0;
    return r;
}

bool kl_drop_decode_measurement(uint16_t id, const uint8_t *v, size_t n,
                                const struct kl_pformat *pf,
                                struct kl_measurement *out)
{
    const struct kl_meas_def *def = kl_drop_meas_def(id);

    if (n < 1)
        return false;
    memset(out, 0, sizeof *out);
    out->id = id;
    out->status = v[0];
    out->def = def;

    /* Value length varies between characteristics and firmware: use what came. */
    size_t vn = n - 1;
    if (vn > 4)
        vn = 4;

    if (def) {
        out->quantity = def->quantity;
        out->value = vn ? int_le(v + 1, vn, def->is_signed) / def->divisor : 0.0;
        return true;
    }
    if (!pf)
        return false;

    bool is_signed;
    if (!pformat_signed(pf->format, &is_signed))
        return false;
    double x = vn ? int_le(v + 1, vn, is_signed) * pow10i(pf->exponent) : 0.0;
    switch (pf->unit) {
    case 0x272F: out->quantity = KL_Q_TEMPERATURE; break;
    case 0x27AD: out->quantity = KL_Q_PERCENT; break;
    case 0x2780: out->quantity = KL_Q_PRESSURE; x *= 1000.0; break; /* bar -> hPa */
    case 0x2701: out->quantity = KL_Q_ALTITUDE; break;
    case 0x2700: out->quantity = KL_Q_INDEX; break;
    default: out->quantity = KL_Q_UNKNOWN; break;
    }
    out->value = x;
    return true;
}

bool kl_drop_settings_decode(const uint8_t *v, size_t n, struct kl_drop_settings *s)
{
    if (n < 9)
        return false;
    memset(s->raw, KL_DROP_U8_IGNORE, sizeof s->raw);
    memcpy(s->raw, v, n < sizeof s->raw ? n : sizeof s->raw);
    s->log_interval_s = (uint32_t)v[0] | ((uint32_t)v[1] << 8) | ((uint32_t)v[2] << 16);
    s->wrap_log = v[3];
    s->tx_rate_s = v[4];
    s->security = v[5];
    s->setup_complete = v[6];
    s->ref_altitude_m = (int16_t)kl_get_le16(v + 7);
    return true;
}

void kl_drop_settings_encode(const struct kl_drop_settings *s,
                             uint8_t out[KL_DROP_SETTINGS_LEN])
{
    memcpy(out, s->raw, KL_DROP_SETTINGS_LEN);
    out[0] = (uint8_t)(s->log_interval_s & 0xFF);
    out[1] = (uint8_t)((s->log_interval_s >> 8) & 0xFF);
    out[2] = (uint8_t)((s->log_interval_s >> 16) & 0xFF);
    out[3] = s->wrap_log;
    out[4] = s->tx_rate_s;
    out[5] = s->security;
    out[6] = s->setup_complete;
    kl_put_le16(out + 7, (uint16_t)s->ref_altitude_m);
}

void kl_drop_action_encode(enum kl_drop_action a, uint8_t out[KL_DROP_COMMANDS_LEN])
{
    memset(out, 0, KL_DROP_COMMANDS_LEN);
    out[a] = 1;
}

bool kl_datetime_valid(const struct kl_datetime *dt)
{
    return dt->year >= 1980 && dt->year <= 2200 && dt->month >= 1 && dt->month <= 12 &&
           dt->day >= 1 && dt->day <= 31 && dt->hour < 24 && dt->minute < 60 &&
           dt->second < 60;
}

bool kl_datetime_decode(const uint8_t *b, size_t n, struct kl_datetime *dt,
                        enum kl_dt_layout *layout)
{
    struct kl_datetime sig, rev;

    if (n < 7)
        return false;
    sig = (struct kl_datetime){kl_get_le16(b), b[2], b[3], b[4], b[5], b[6]};
    rev = (struct kl_datetime){kl_get_le16(b + 5), b[4], b[3], b[2], b[1], b[0]};
    if (kl_datetime_valid(&sig)) {
        *dt = sig;
        if (layout)
            *layout = KL_DT_SIG;
        return true;
    }
    if (kl_datetime_valid(&rev)) {
        *dt = rev;
        if (layout)
            *layout = KL_DT_REVERSED;
        return true;
    }
    return false;
}

void kl_datetime_encode(const struct kl_datetime *dt, enum kl_dt_layout layout,
                        uint8_t out[7])
{
    if (layout == KL_DT_REVERSED) {
        out[0] = dt->second;
        out[1] = dt->minute;
        out[2] = dt->hour;
        out[3] = dt->day;
        out[4] = dt->month;
        kl_put_le16(out + 5, dt->year);
    } else {
        kl_put_le16(out, dt->year);
        out[2] = dt->month;
        out[3] = dt->day;
        out[4] = dt->hour;
        out[5] = dt->minute;
        out[6] = dt->second;
    }
}
