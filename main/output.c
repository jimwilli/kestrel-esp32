#include "output.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "esp_timer.h"
#include "kestrel/units.h"
#include "sdkconfig.h"

static bool s_clock_set;
static int64_t s_offset_us; /* Unix time (us) minus esp_timer time */

bool clock_is_set(void) { return s_clock_set; }

void clock_set_utc(const struct kl_datetime *dt)
{
    struct tm tm = {
        .tm_year = dt->year - 1900, .tm_mon = dt->month - 1, .tm_mday = dt->day,
        .tm_hour = dt->hour, .tm_min = dt->minute, .tm_sec = dt->second,
    };
    time_t t = mktime(&tm); /* TZ is UTC (set in app_main) */
    struct timeval tv = {.tv_sec = t};

    settimeofday(&tv, NULL);
    s_offset_us = (int64_t)t * 1000000 - esp_timer_get_time();
    s_clock_set = true;
}

static void format_uptime(int64_t us, char out[TS_LEN])
{
    int64_t s = us / 1000000;
    snprintf(out, TS_LEN, "boot+%02d:%02d:%02d", (int)(s / 3600), (int)(s / 60 % 60),
             (int)(s % 60));
}

static bool to_tm(int64_t mono_us, struct tm *tm)
{
    if (!s_clock_set)
        return false;
    time_t t = (time_t)((mono_us + s_offset_us + 500000) / 1000000);
    gmtime_r(&t, tm);
    return true;
}

void format_ts(int64_t mono_us, char out[TS_LEN])
{
    struct tm tm;

    if (to_tm(mono_us, &tm))
        strftime(out, TS_LEN, "%Y-%m-%dT%H:%M:%SZ", &tm);
    else
        format_uptime(mono_us, out);
}

void format_tod(int64_t mono_us, char out[TS_LEN])
{
    struct tm tm;

    if (to_tm(mono_us, &tm))
        strftime(out, TS_LEN, "%H:%M:%SZ", &tm);
    else
        format_uptime(mono_us, out);
}

void say(int64_t mono_us, const char *who, const char *fmt, ...)
{
    char ts[TS_LEN];
    va_list ap;

    format_ts(mono_us, ts);
    printf("%s  %s  ", ts, who);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

static const char *short_label(const struct kl_measurement *m)
{
    static const struct {
        uint16_t id;
        const char *label;
    } shorts[] = {
        {0x0001, "T"},  {0x0002, "RH"}, {0x0003, "HI"},  {0x0004, "DP"},
        {0x0005, "WB"}, {0x0006, "dT"}, {0x0007, "SP"},  {0x0008, "BP"},
        {0x0009, "PT"}, {0x000A, "DA"}, {0x000B, "HR"},  {0x000C, "MC"},
        {0x000D, "RAD"}, {0x000E, "THI-NRC"}, {0x000F, "THI-Y"},
    };
    for (size_t i = 0; i < sizeof shorts / sizeof shorts[0]; i++)
        if (shorts[i].id == m->id)
            return shorts[i].label;
    return m->def ? m->def->key : "?";
}

static double convert(enum kl_quantity q, double v, const char **unit, int *dec)
{
#if CONFIG_KESTREL_UNITS_US
    const bool f = true, inhg = true, metres = false, grains = true;
#elif CONFIG_KESTREL_UNITS_METRIC
    const bool f = false, inhg = false, metres = true, grains = false;
#else
    const bool f = false, inhg = false, metres = false, grains = false;
#endif
    switch (q) {
    case KL_Q_TEMPERATURE:
        *unit = f ? "°F" : "°C";
        *dec = 1;
        return f ? kl_c_to_f(v) : v;
    case KL_Q_TEMP_DIFF:
        *unit = f ? "°F" : "°C";
        *dec = 1;
        return f ? kl_cdiff_to_fdiff(v) : v;
    case KL_Q_PERCENT:
        *unit = "%";
        *dec = 1;
        return v;
    case KL_Q_PRESSURE:
        *unit = inhg ? " inHg" : " hPa";
        *dec = inhg ? 2 : 1;
        return inhg ? kl_hpa_to_inhg(v) : v;
    case KL_Q_ALTITUDE:
        *unit = metres ? " m" : " ft";
        *dec = 0;
        return metres ? v : kl_m_to_ft(v);
    case KL_Q_MIX_RATIO:
        *unit = grains ? " gr/lb" : " g/kg";
        *dec = 1;
        return grains ? kl_gkg_to_grlb(v) : v;
    case KL_Q_INDEX:
        *unit = "";
        *dec = 1;
        return v;
    default:
        *unit = "";
        *dec = 2;
        return v;
    }
}

size_t format_measurement(const struct kl_measurement *m, char *out, size_t n)
{
    const char *unit;
    int dec, r;

    if (!(m->status & KL_MEAS_VALID)) {
        r = snprintf(out, n, "  %s ---", short_label(m));
    } else {
        double v = convert(m->quantity, m->value, &unit, &dec);
        r = snprintf(out, n, "  %s %.*f%s", short_label(m), dec, v, unit);
    }
    return r < 0 ? 0 : ((size_t)r < n ? (size_t)r : n - 1);
}
