#include "report.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "kestrel/units.h"
#include "sdkconfig.h"

#define S_US 1000000LL
#define WINDOW_US ((int64_t)CONFIG_KESTREL_REPORT_INTERVAL_S * S_US)
#define BODY_MAX (40 * 1024) /* bytes of messages kept for one window */
#define BODY_STEP 4096

static const char *TAG = "report";

/* ---------- clock ---------- */

static bool s_clock_set;
static int64_t s_offset_us; /* Unix time (us) minus esp_timer time */

static void window_align(void);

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
    s_offset_us = (int64_t)t * S_US - esp_timer_get_time();
    s_clock_set = true;
    window_align();
}

void format_ts(int64_t mono_us, char out[TS_LEN])
{
    if (s_clock_set) {
        time_t t = (time_t)((mono_us + s_offset_us + S_US / 2) / S_US);
        struct tm tm;
        gmtime_r(&t, &tm);
        strftime(out, TS_LEN, "%Y-%m-%dT%H:%M:%SZ", &tm);
    } else {
        int64_t s = (mono_us + S_US / 2) / S_US;
        snprintf(out, TS_LEN, "boot+%02d:%02d:%02d", (int)(s / 3600), (int)(s / 60 % 60),
                 (int)(s % 60));
    }
}

/* ---------- the window being collected ---------- */

struct window {
    char head[96]; /* {"window_start":...,"messages":[ */
    char tail[48]; /* ],"dropped":N} */
    char *body;    /* messages, comma separated */
    size_t len;
};

static char *s_body;
static size_t s_len, s_cap;
static unsigned s_count, s_dropped;
static int64_t s_start, s_end; /* esp_timer times */
static QueueHandle_t s_printq;

static void window_align(void)
{
    if (s_clock_set) {
        /* End on the next whole multiple of the window in UTC (whole minutes). */
        int64_t wall = esp_timer_get_time() + s_offset_us;
        s_end = (wall / WINDOW_US + 1) * WINDOW_US - s_offset_us;
    } else {
        s_end = s_start + WINDOW_US;
    }
}

static bool reserve(size_t more)
{
    if (s_len + more + 1 <= s_cap)
        return true;
    size_t cap = s_cap;
    while (s_len + more + 1 > cap)
        cap += BODY_STEP;
    if (cap > BODY_MAX)
        return false;
    char *b = realloc(s_body, cap);
    if (!b)
        return false;
    s_body = b;
    s_cap = cap;
    return true;
}

/* Append a complete message (a JSON object) to the window. */
static void add_message(const char *json, size_t n)
{
    if (!reserve(n + 1)) {
        s_dropped++;
        return;
    }
    if (s_count++)
        s_body[s_len++] = ',';
    memcpy(s_body + s_len, json, n);
    s_len += n;
    s_body[s_len] = '\0';
}

/* JSON string (with quotes) for s, or null. Returns the length written. */
static size_t json_str(char *out, size_t n, const char *s)
{
    size_t o = 0;

    if (!s)
        return (size_t)snprintf(out, n, "null");
    if (o < n)
        out[o++] = '"';
    for (; *s && o + 7 < n; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            out[o++] = '\\';
            out[o++] = (char)c;
        } else if (c < 0x20) {
            o += (size_t)snprintf(out + o, n - o, "\\u%04x", c);
        } else {
            out[o++] = (char)c;
        }
    }
    if (o < n)
        out[o++] = '"';
    out[o < n ? o : n - 1] = '\0';
    return o;
}

static size_t message_head(char *out, size_t n, int64_t mono, const char *type,
                           const char *device, const char *address)
{
    char ts[TS_LEN];
    size_t o;

    format_ts(mono, ts);
    o = (size_t)snprintf(out, n, "{\"time\":\"%s\",\"type\":\"%s\",\"device\":", ts, type);
    o += json_str(out + o, n - o, device);
    o += (size_t)snprintf(out + o, n - o, ",\"address\":");
    o += json_str(out + o, n - o, address);
    return o;
}

void report_event(int64_t mono, const char *device, const char *address, const char *type,
                  const char *fmt, ...)
{
    char text[200], json[400];
    size_t o;
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    o = message_head(json, sizeof json, mono, type, device, address);
    o += (size_t)snprintf(json + o, sizeof json - o, ",\"message\":");
    o += json_str(json + o, sizeof json - o, text);
    o += (size_t)snprintf(json + o, sizeof json - o, "}");
    if (o < sizeof json)
        add_message(json, o);
    else
        s_dropped++;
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
        *unit = inhg ? "inHg" : "hPa";
        *dec = inhg ? 2 : 1;
        return inhg ? kl_hpa_to_inhg(v) : v;
    case KL_Q_ALTITUDE:
        *unit = metres ? "m" : "ft";
        *dec = 0;
        return metres ? v : kl_m_to_ft(v);
    case KL_Q_MIX_RATIO:
        *unit = grains ? "gr/lb" : "g/kg";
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

void report_reading(int64_t mono, const char *device, const char *address,
                    const struct kl_measurement *m, const bool *have, int n)
{
    char json[1200];
    size_t o = message_head(json, sizeof json, mono, "reading", device, address);
    bool first = true;

    o += (size_t)snprintf(json + o, sizeof json - o, ",\"readings\":{");
    for (int i = 0; i < n && o < sizeof json; i++) {
        const unsigned need = KL_MEAS_EXISTS | KL_MEAS_ENABLED;
        if (!have[i] || (m[i].status & need) != need)
            continue;
        const char *unit;
        int dec;
        double v = convert(m[i].quantity, m[i].value, &unit, &dec);
        char key[24];
        if (m[i].def)
            snprintf(key, sizeof key, "%s", m[i].def->key);
        else
            snprintf(key, sizeof key, "id_0x%04x", m[i].id);
        o += (size_t)snprintf(json + o, sizeof json - o, "%s\"%s\":{\"value\":", first ? "" : ",",
                              key);
        if (m[i].status & KL_MEAS_VALID)
            o += (size_t)snprintf(json + o, sizeof json - o, "%.*f", dec, v);
        else
            o += (size_t)snprintf(json + o, sizeof json - o, "null");
        o += (size_t)snprintf(json + o, sizeof json - o, ",\"unit\":\"%s\"}", unit);
        first = false;
    }
    o += (size_t)snprintf(json + o, sizeof json - o, "}}");
    if (o < sizeof json)
        add_message(json, o);
    else
        s_dropped++;
}

/* ---------- printing ---------- */

/* Printing runs in its own task, so a slow console never holds up Bluetooth. */
static void printer_task(void *arg)
{
    struct window w;

    for (;;) {
        if (xQueueReceive(s_printq, &w, portMAX_DELAY) != pdTRUE)
            continue;
        fputs(w.head, stdout);
        if (w.body)
            fwrite(w.body, 1, w.len, stdout);
        fputs(w.tail, stdout);
        fflush(stdout);
        free(w.body);
    }
}

void report_tick(int64_t now)
{
    char start[TS_LEN], end[TS_LEN];
    struct window w;

    if (now < s_end)
        return;
    format_ts(s_start, start);
    format_ts(s_end, end);
    snprintf(w.head, sizeof w.head, "{\"window_start\":\"%s\",\"window_end\":\"%s\",\"messages\":[",
             start, end);
    if (s_dropped)
        snprintf(w.tail, sizeof w.tail, "],\"dropped\":%u}\n", s_dropped);
    else
        snprintf(w.tail, sizeof w.tail, "]}\n");
    w.body = s_body;
    w.len = s_len;
    if (xQueueSend(s_printq, &w, 0) != pdTRUE) {
        ESP_LOGW(TAG, "console is behind: a report was not printed");
        free(s_body);
    }
    s_body = NULL;
    s_len = s_cap = 0;
    s_count = s_dropped = 0;
    s_start = s_end;
    window_align();
    if (s_end <= now) { /* fell behind: start afresh */
        s_start = now;
        window_align();
    }
}

void report_init(void)
{
    s_printq = xQueueCreate(2, sizeof(struct window));
    xTaskCreate(printer_task, "report", 3072, NULL, 1, NULL);
    s_start = esp_timer_get_time();
    window_align();
}
