#include "report.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "cbor.h"
#include "config.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "kestrel/link.h"
#include "kestrel/units.h"
#include "gps.h"
#include "net.h"
#include "sdkconfig.h"
#include "xtask.h"

static const char *TAG = "report";

#define S_US 1000000LL
#define SLOTS CONFIG_KESTREL_MAX_DEVICES
#define MAX_MEAS 15
#define MAX_ROWS 200 /* per device per window */
#define MAX_EVENTS 64
#define CBOR_VERSION 1

/* ---------- clock ---------- */

static portMUX_TYPE s_clock_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_clock_set;
static int64_t s_offset_us;      /* Unix time (us) minus esp_timer time */
static int s_clock_src = -1;     /* enum clock_source, or -1 */
static int64_t s_gps_set;        /* esp_timer time the GPS last set the clock */
/* Set by clock changes in other tasks, handled in report_tick(). */
static volatile int s_clock_event = -1; /* source to report, or -1 */
static volatile bool s_realign;

#define GPS_REFRESH_US (10 * 60 * S_US) /* how often GPS time is applied again */
#define GPS_FRESH_US (30 * 60 * S_US)   /* NTP is ignored this long after GPS time */

static int64_t window_us(void) { return (int64_t)g_cfg.report_s * S_US; }

bool clock_is_set(void) { return s_clock_set; }

bool clock_is_accurate(void)
{
    int src = s_clock_src;
    return src == CLOCK_NTP || src == CLOCK_GPS_PPS || src == CLOCK_GPS;
}

static int64_t offset(void)
{
    int64_t o;
    portENTER_CRITICAL(&s_clock_lock);
    o = s_offset_us;
    portEXIT_CRITICAL(&s_clock_lock);
    return o;
}

/* report: whether report_tick() records the change (watch.c records DROP's itself). */
int64_t clock_now_us(void) { return esp_timer_get_time() + offset(); }

static void set_offset(int64_t o, int src, bool report)
{
    portENTER_CRITICAL(&s_clock_lock);
    s_offset_us = o;
    s_clock_set = true;
    portEXIT_CRITICAL(&s_clock_lock);
    if (report && src != s_clock_src)
        s_clock_event = src;
    s_clock_src = src;
    s_realign = true;
}

static void set_offset_from_system(int src, bool report)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    set_offset((int64_t)tv.tv_sec * S_US + tv.tv_usec - esp_timer_get_time(), src, report);
}

static void window_align(void);

/* From a DROP: only until something better sets the clock. */
void clock_set_utc(const struct kl_datetime *dt)
{
    if (s_clock_set)
        return;
    struct tm tm = {
        .tm_year = dt->year - 1900, .tm_mon = dt->month - 1, .tm_mday = dt->day,
        .tm_hour = dt->hour, .tm_min = dt->minute, .tm_sec = dt->second,
    };
    struct timeval tv = {.tv_sec = mktime(&tm)}; /* TZ is UTC (set in app_main) */

    settimeofday(&tv, NULL);
    set_offset_from_system(CLOCK_DROP, false);
}

/* SNTP has set the system time. GPS time, while fresh, takes precedence. */
void clock_set_from_system(void)
{
    if ((s_clock_src == CLOCK_GPS_PPS || s_clock_src == CLOCK_GPS) &&
        esp_timer_get_time() - s_gps_set < GPS_FRESH_US) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        int64_t d = (int64_t)tv.tv_sec * S_US + tv.tv_usec - (esp_timer_get_time() + offset());
        ESP_LOGW(TAG, "NTP time differs from GPS time by %lld ms; keeping GPS time",
                 (long long)(d / 1000));
        /* Put the system time back on GPS time. */
        int64_t u = esp_timer_get_time() + offset();
        struct timeval g = {.tv_sec = u / S_US, .tv_usec = u % S_US};
        settimeofday(&g, NULL);
        return;
    }
    set_offset_from_system(CLOCK_NTP, false);
    s_clock_event = CLOCK_NTP; /* every NTP sync is reported */
}

void clock_set_gps(int64_t unix_us, int64_t mono_us, bool pps)
{
    int src = pps ? CLOCK_GPS_PPS : CLOCK_GPS;
    int64_t now = esp_timer_get_time();
    bool gps_now = s_clock_src == CLOCK_GPS_PPS || s_clock_src == CLOCK_GPS;

    /* NMEA alone does not replace pulse-timed GPS while that is fresh. */
    if (!pps && s_clock_src == CLOCK_GPS_PPS && now - s_gps_set < GPS_FRESH_US)
        return;
    if (gps_now && src == s_clock_src && now - s_gps_set < GPS_REFRESH_US)
        return;
    int64_t o = unix_us - mono_us;
    if (s_clock_set && gps_now)
        ESP_LOGD(TAG, "GPS clock correction %lld us", (long long)(o - offset()));
    set_offset(o, src, true);
    s_gps_set = now;
    int64_t u = now + o;
    struct timeval tv = {.tv_sec = u / S_US, .tv_usec = u % S_US};
    settimeofday(&tv, NULL);
}

void format_ts(int64_t mono, char out[TS_LEN])
{
    if (s_clock_set) {
        time_t t = (time_t)((mono + offset() + S_US / 2) / S_US);
        struct tm tm;
        gmtime_r(&t, &tm);
        strftime(out, TS_LEN, "%Y-%m-%dT%H:%M:%SZ", &tm);
    } else {
        int64_t s = (mono + S_US / 2) / S_US;
        snprintf(out, TS_LEN, "boot+%02d:%02d:%02d", (int)(s / 3600), (int)(s / 60 % 60),
                 (int)(s % 60));
    }
}

const char *reason_text(int r, char *buf, size_t n)
{
    switch (r) {
    case 0x08: return "signal lost";
    case 0x13: return "closed by the device";
    case 0x15: return "device powered off";
    case 0x16: return "closed by the ESP32";
    case 0x22: return "link layer timeout";
    case 0x3E: return "connection could not be established";
    case REASON_NOT_FOUND: return "not found";
    case REASON_NO_READINGS: return "no readings";
    case REASON_SETUP: return "setup failed";
    case REASON_NO_CONNECTION: return "all connections in use";
    case REASON_ERROR: return "error";
    }
    snprintf(buf, n, "error 0x%x", r);
    return buf;
}

static void fmt_duration(int64_t s, char *out, size_t n)
{
    if (s % 3600 == 0 && s)
        snprintf(out, n, "%d h", (int)(s / 3600));
    else if (s >= 3600)
        snprintf(out, n, "%d h %d min", (int)(s / 3600), (int)(s / 60 % 60));
    else if (s % 60 == 0 && s)
        snprintf(out, n, "%d min", (int)(s / 60));
    else
        snprintf(out, n, "%d s", (int)s);
}

/* ---------- the window being collected ---------- */

struct row {
    int64_t t;
    uint16_t valid; /* bit per column */
    int16_t v[MAX_MEAS];
};

struct event {
    int64_t t;
    uint32_t seq;
    uint8_t code;
    int64_t a, b, c;
};

struct wdev {
    bool used;
    char name[KL_DROP_NAME_MAX + 1], address[18], serial[24];
    uint16_t model;
    int ncols;
    uint16_t ids[MAX_MEAS];
    struct row *rows;
    int nrows;
    struct event *evs;
    int nevs;
    uint32_t *row_seq;
    unsigned dropped;
};

static struct wdev s_w[SLOTS];
static struct event s_gev[16]; /* gateway events */
static int s_ngev;
static uint32_t s_seq;
static int64_t s_start, s_end;
static QueueHandle_t s_printq;

/* GPS at the end of the window. */
static bool s_gps_on;
static struct gps_info s_gps;
static uint32_t s_gps_pps_prev, s_gps_pps; /* pulses in this window */

static void window_align(void)
{
    if (s_clock_set) {
        /* End on the next whole multiple of the window in UTC. */
        int64_t o = offset(), wall = esp_timer_get_time() + o;
        s_end = (wall / window_us() + 1) * window_us() - o;
    } else {
        s_end = s_start + window_us();
    }
}

static struct wdev *wdev_for(const struct report_dev *d)
{
    if (d->slot < 0 || d->slot >= SLOTS)
        return NULL;
    struct wdev *w = &s_w[d->slot];
    if (!w->used) {
        memset(w, 0, sizeof *w);
        w->used = true;
    }
    snprintf(w->name, sizeof w->name, "%s", d->name ? d->name : "");
    snprintf(w->address, sizeof w->address, "%s", d->address ? d->address : "");
    snprintf(w->serial, sizeof w->serial, "%s", d->serial ? d->serial : "");
    w->model = d->model;
    return w;
}

void report_event(int64_t t, const struct report_dev *d, enum ev_code code, int64_t a, int64_t b,
                  int64_t c)
{
    struct event e = {.t = t, .seq = s_seq++, .code = (uint8_t)code, .a = a, .b = b, .c = c};
    struct wdev *w = d ? wdev_for(d) : NULL;

    if (!w) {
        if (s_ngev < (int)(sizeof s_gev / sizeof s_gev[0]))
            s_gev[s_ngev++] = e;
        return;
    }
    if (w->nevs >= MAX_EVENTS) {
        w->dropped++;
        return;
    }
    if (!w->evs && !(w->evs = malloc(MAX_EVENTS * sizeof *w->evs))) {
        w->dropped++;
        return;
    }
    w->evs[w->nevs++] = e;
}

static int column(struct wdev *w, uint16_t id)
{
    for (int i = 0; i < w->ncols; i++)
        if (w->ids[i] == id)
            return i;
    if (w->ncols >= MAX_MEAS)
        return -1;
    /* Keep columns in id order. Columns only grow, so rows stay valid if
     * the new one goes last; insert in order only while there are no rows. */
    int at = w->ncols;
    if (w->nrows == 0)
        while (at > 0 && w->ids[at - 1] > id) {
            w->ids[at] = w->ids[at - 1];
            at--;
        }
    w->ids[at] = id;
    w->ncols++;
    return at;
}

/* Sample slot of each device's last kept reading (kept across windows). */
static int64_t s_sample_slot[SLOTS];
static bool s_sample_any[SLOTS];

void report_reading(int64_t t, const struct report_dev *d, const struct kl_measurement *m,
                    const bool *have, int n)
{
    struct wdev *w = wdev_for(d);
    if (!w)
        return;
    if (g_cfg.sample_s && d->slot >= 0 && d->slot < SLOTS) {
        /* Keep the first reading at or after each multiple of the sample interval. */
        int64_t us = (int64_t)g_cfg.sample_s * S_US;
        int64_t at = t + (s_clock_set ? offset() : 0);
        int64_t slot = at >= 0 ? at / us : (at - us + 1) / us;
        if (s_sample_any[d->slot] && slot == s_sample_slot[d->slot])
            return;
        s_sample_slot[d->slot] = slot;
        s_sample_any[d->slot] = true;
    }
    if (w->nrows >= MAX_ROWS) {
        w->dropped++;
        return;
    }
    if (!w->rows) {
        w->rows = malloc(MAX_ROWS * sizeof *w->rows);
        w->row_seq = malloc(MAX_ROWS * sizeof *w->row_seq);
        if (!w->rows || !w->row_seq) {
            free(w->rows);
            free(w->row_seq);
            w->rows = NULL;
            w->row_seq = NULL;
            w->dropped++;
            return;
        }
    }
    /* Columns first (they may be reordered while there are no rows). */
    const unsigned need = KL_MEAS_EXISTS | KL_MEAS_ENABLED;
    for (int i = 0; i < n; i++)
        if (have[i] && m[i].def && (m[i].status & need) == need)
            column(w, m[i].id);

    struct row *r = &w->rows[w->nrows];
    memset(r, 0, sizeof *r);
    r->t = t;
    for (int i = 0; i < n; i++) {
        if (!have[i] || !m[i].def || (m[i].status & need) != need ||
            !(m[i].status & KL_MEAS_VALID))
            continue;
        int col = column(w, m[i].id);
        if (col < 0)
            continue;
        double raw = round(m[i].value * m[i].def->divisor);
        if (raw < INT16_MIN || raw > INT16_MAX)
            continue;
        r->v[col] = (int16_t)raw;
        r->valid |= (uint16_t)(1u << col);
    }
    w->row_seq[w->nrows] = s_seq++;
    w->nrows++;
}

static void wdev_reset(struct wdev *w)
{
    free(w->rows);
    free(w->row_seq);
    free(w->evs);
    memset(w, 0, sizeof *w);
}

/* ---------- CBOR ---------- */

/* Seconds from the window start, rounded (negative for earlier times). */
static int64_t off_s(int64_t t) { return llround((double)(t - s_start) / S_US); }

static int event_nargs(uint8_t code)
{
    switch (code) {
    case EV_START: case EV_MISSED: case EV_RECONNECT_FAILED: case EV_RECONNECTED: return 3;
    case EV_DROP_CLOCK: return 3;
    case EV_WATCHING: case EV_RECONNECT_ATTEMPT: case EV_GAVE_UP: case EV_CLOCK: return 2;
    case EV_TABLE_FULL: case EV_CONNECT_FAILED: return 1;
    default: return 0;
    }
}

/* Key 11: the gateway's GPS at the end of the window. */
static void encode_gps(struct cbor *c)
{
    const struct gps_info *g = &s_gps;
    bool pos = g->have_pos, moving = pos && g->course_dd >= 0;
    int keys = 5 + (pos ? 4 : 0) + (pos && g->have_alt ? 1 : 0) + (moving ? 1 : 0) +
               (g->hdop_x10 ? 1 : 0);

    cbor_uint(c, 11);
    cbor_map(c, keys);
    cbor_uint(c, 0);
    cbor_uint(c, g->state);
    if (pos) {
        cbor_uint(c, 1); /* when the position was measured: offset from window start, s */
        cbor_int(c, off_s(g->fix_mono));
        cbor_uint(c, 2);
        cbor_int(c, g->lat_e7);
        cbor_uint(c, 3);
        cbor_int(c, g->lon_e7);
        if (g->have_alt) {
            cbor_uint(c, 4);
            cbor_int(c, g->alt_ft);
        }
        cbor_uint(c, 5);
        cbor_int(c, g->speed_dkn);
        if (moving) {
            cbor_uint(c, 6);
            cbor_int(c, g->course_dd);
        }
    }
    cbor_uint(c, 7);
    cbor_uint(c, g->sats_used);
    cbor_uint(c, 8);
    cbor_uint(c, g->sats_view);
    cbor_uint(c, 12);
    cbor_uint(c, g->sats_heard);
    if (g->hdop_x10) {
        cbor_uint(c, 9);
        cbor_uint(c, g->hdop_x10);
    }
    cbor_uint(c, 10);
    cbor_uint(c, s_gps_pps);
}

/* Keys 1 (or 8) and 2: when the window started, and its length. */
static void encode_window(struct cbor *c)
{
    if (s_clock_set) {
        cbor_uint(c, 1); /* window start, Unix seconds */
        cbor_int(c, (s_start + offset() + S_US / 2) / S_US);
    } else {
        cbor_uint(c, 8); /* window start, seconds since boot */
        cbor_int(c, (s_start + S_US / 2) / S_US);
    }
    cbor_uint(c, 2);
    cbor_uint(c, (uint64_t)((s_end - s_start + S_US / 2) / S_US));
}

static void encode_device(struct cbor *c, const struct wdev *w)
{
    int keys = 8 + (w->name[0] ? 1 : 0) + (w->dropped ? 1 : 0) + (s_gps_on ? 1 : 0);

    cbor_map(c, keys);
    cbor_uint(c, 0);
    cbor_uint(c, CBOR_VERSION);
    encode_window(c);
    cbor_uint(c, 3);
    cbor_uint(c, w->model);
    cbor_uint(c, 4);
    cbor_text(c, gateway_id());
    if (w->name[0]) {
        cbor_uint(c, 9);
        cbor_text(c, w->name);
    }
    cbor_uint(c, 5);
    cbor_array(c, w->ncols);
    for (int i = 0; i < w->ncols; i++)
        cbor_uint(c, w->ids[i]);
    cbor_uint(c, 6);
    cbor_array(c, w->nrows);
    for (int r = 0; r < w->nrows; r++) {
        const struct row *row = &w->rows[r];
        cbor_array(c, 1 + w->ncols);
        cbor_int(c, off_s(row->t));
        for (int i = 0; i < w->ncols; i++) {
            if (row->valid & (1u << i))
                cbor_int(c, row->v[i]);
            else
                cbor_null(c);
        }
    }
    cbor_uint(c, 7);
    cbor_array(c, w->nevs);
    for (int i = 0; i < w->nevs; i++) {
        const struct event *e = &w->evs[i];
        int nargs = event_nargs(e->code);
        cbor_array(c, 2 + nargs);
        cbor_int(c, off_s(e->t));
        cbor_uint(c, e->code);
        if (e->code == EV_MISSED) {
            cbor_int(c, e->a);
            cbor_int(c, off_s(e->b));
            if (e->c)
                cbor_int(c, off_s(e->c));
            else
                cbor_null(c);
            continue;
        }
        const int64_t args[3] = {e->a, e->b, e->c};
        for (int k = 0; k < nargs; k++)
            cbor_int(c, args[k]);
    }
    if (w->dropped) {
        cbor_uint(c, 10);
        cbor_uint(c, w->dropped);
    }
    if (s_gps_on)
        encode_gps(c);
}

static void publish_device(const struct wdev *w)
{
    size_t cap = 64 + 64 + 80 + (size_t)w->ncols * 3 + (size_t)w->nrows * (4 + w->ncols * 3) +
                 (size_t)w->nevs * 24;
    uint8_t *buf = malloc(cap);
    struct cbor c;
    char topic[CFG_STR + 32];

    if (!buf) {
        ESP_LOGW(TAG, "no memory for a report");
        return;
    }
    cbor_init(&c, buf, cap);
    encode_device(&c, w);
    if (c.overflow) {
        ESP_LOGE(TAG, "report did not fit in %u bytes", (unsigned)cap);
    } else {
        snprintf(topic, sizeof topic, "%s/%s", g_cfg.topic,
                 w->serial[0] ? w->serial : w->address);
        net_publish(topic, buf, c.len);
    }
    free(buf);
}

/* The gateway's own position, for a window in which no DROP had anything to say. */
static void publish_position(void)
{
    uint8_t buf[160];
    struct cbor c;
    char topic[CFG_STR + 32];

    cbor_init(&c, buf, sizeof buf);
    cbor_map(&c, 5);
    cbor_uint(&c, 0);
    cbor_uint(&c, CBOR_VERSION);
    encode_window(&c);
    cbor_uint(&c, 4);
    cbor_text(&c, gateway_id());
    encode_gps(&c);
    if (c.overflow) {
        ESP_LOGE(TAG, "position did not fit in %u bytes", (unsigned)sizeof buf);
        return;
    }
    snprintf(topic, sizeof topic, "%s/%s", g_cfg.topic, gateway_id());
    net_publish(topic, buf, c.len);
}

/* ---------- console JSON ---------- */

struct text {
    char *p;
    size_t len, cap;
    bool full;
};

static void tprintf(struct text *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void tprintf(struct text *t, const char *fmt, ...)
{
    va_list ap;
    if (t->full)
        return;
    for (;;) {
        va_start(ap, fmt);
        int n = vsnprintf(t->p + t->len, t->cap - t->len, fmt, ap);
        va_end(ap);
        if (n < 0)
            return;
        if (t->len + (size_t)n < t->cap) {
            t->len += (size_t)n;
            return;
        }
        size_t cap = t->cap * 2 + (size_t)n;
        char *p = realloc(t->p, cap);
        if (!p) {
            t->full = true;
            t->p[t->len] = '\0';
            return;
        }
        t->p = p;
        t->cap = cap;
    }
}

static void tstr(struct text *t, const char *s)
{
    if (!s || !*s) {
        tprintf(t, "null");
        return;
    }
    tprintf(t, "\"");
    for (; *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\')
            tprintf(t, "\\%c", ch);
        else if (ch < 0x20)
            tprintf(t, "\\u%04x", ch);
        else
            tprintf(t, "%c", ch);
    }
    tprintf(t, "\"");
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
    case KL_Q_TEMPERATURE: *unit = f ? "°F" : "°C"; *dec = 1; return f ? kl_c_to_f(v) : v;
    case KL_Q_TEMP_DIFF: *unit = f ? "°F" : "°C"; *dec = 1; return f ? kl_cdiff_to_fdiff(v) : v;
    case KL_Q_PERCENT: *unit = "%"; *dec = 1; return v;
    case KL_Q_PRESSURE: *unit = inhg ? "inHg" : "hPa"; *dec = inhg ? 2 : 1;
        return inhg ? kl_hpa_to_inhg(v) : v;
    case KL_Q_ALTITUDE: *unit = metres ? "m" : "ft"; *dec = 0; return metres ? v : kl_m_to_ft(v);
    case KL_Q_MIX_RATIO: *unit = grains ? "gr/lb" : "g/kg"; *dec = 1;
        return grains ? kl_gkg_to_grlb(v) : v;
    case KL_Q_INDEX: *unit = ""; *dec = 1; return v;
    default: *unit = ""; *dec = 2; return v;
    }
}

static const char *event_type(uint8_t code)
{
    static const char *names[] = {
        "?", "start", "table_full", "found", "watching", "connect_failed", "missed",
        "reconnect_attempt", "reconnect_failed", "reconnected", "gave_up", "heard_again", "clock",
        "drop_clock",
    };
    return code < sizeof names / sizeof names[0] ? names[code] : "?";
}

static void event_text(const struct event *e, const struct wdev *w, char *out, size_t n)
{
    char r[24], d1[24], d2[24], t1[TS_LEN], t2[TS_LEN];

    switch (e->code) {
    case EV_START:
        fmt_duration(e->b, d1, sizeof d1);
        fmt_duration(e->c, d2, sizeof d2);
        snprintf(out, n, "listening for Kestrel DROPs (up to %d connected at once; reconnect "
                 "every %s for %s)", (int)e->a, d1, d2);
        break;
    case EV_TABLE_FULL:
        snprintf(out, n, "a new DROP was heard, but %d are already remembered", (int)e->a);
        break;
    case EV_FOUND: {
        const char *model = w ? kl_drop_model_name(w->model) : NULL;
        snprintf(out, n, "%s heard; connecting", model ? model : "DROP");
        break;
    }
    case EV_WATCHING:
        snprintf(out, n, "watching %d measurements, an update every %d s", (int)e->a, (int)e->b);
        break;
    case EV_CONNECT_FAILED:
        snprintf(out, n, "connect failed (%s); will try again when it is heard",
                 reason_text((int)e->a, r, sizeof r));
        break;
    case EV_MISSED:
        format_ts(e->b, t1);
        if (e->c) {
            format_ts(e->c, t2);
            snprintf(out, n, "missed reading: disconnected at %s (%s); last reading %s", t1,
                     reason_text((int)e->a, r, sizeof r), t2);
        } else {
            snprintf(out, n, "missed reading: disconnected at %s (%s) before the first reading",
                     t1, reason_text((int)e->a, r, sizeof r));
        }
        break;
    case EV_RECONNECT_ATTEMPT:
        snprintf(out, n, "attempt %d of %d", (int)e->a, (int)e->b);
        break;
    case EV_RECONNECT_FAILED:
        if (e->a)
            snprintf(out, n, "attempt %d of %d failed (%s)", (int)e->a, (int)e->b,
                     reason_text((int)e->c, r, sizeof r));
        else
            snprintf(out, n, "reconnect failed (%s); waiting to hear it again",
                     reason_text((int)e->c, r, sizeof r));
        break;
    case EV_RECONNECTED:
        fmt_duration(e->c, d1, sizeof d1);
        if (e->a)
            snprintf(out, n, "attempt %d of %d succeeded; watching again (away %s)", (int)e->a,
                     (int)e->b, d1);
        else
            snprintf(out, n, "reconnected; watching again (away %s)", d1);
        break;
    case EV_GAVE_UP:
        fmt_duration(e->b, d1, sizeof d1);
        snprintf(out, n, "gave up after %d attempts over %s; will reconnect if it is heard "
                 "advertising", (int)e->a, d1);
        break;
    case EV_HEARD_AGAIN:
        snprintf(out, n, "heard advertising again; connecting");
        break;
    case EV_CLOCK:
        if (e->a == CLOCK_NTP)
            snprintf(out, n, "clock set from NTP server %s", g_cfg.ntp);
        else if (e->a == CLOCK_GPS_PPS)
            snprintf(out, n, "clock set from GPS time and time pulse");
        else if (e->a == CLOCK_GPS)
            snprintf(out, n, "clock set from GPS time (no time pulse; within about a second)");
        else
            snprintf(out, n, "clock set from this DROP");
        break;
    case EV_DROP_CLOCK: {
        long long off = e->a < 0 ? -e->a : e->a;
        const char *dir = e->a < 0 ? "behind" : "ahead";
        if (e->b == 0)
            snprintf(out, n, "DROP clock was %lld s %s; set to UTC", off, dir);
        else if (e->b == 1)
            snprintf(out, n, "DROP clock is %lld s %s; the DROP refused the new time (%s)", off,
                     dir, kl_nack_reason_name((uint16_t)e->c));
        else
            snprintf(out, n, "DROP clock is %lld s %s; no reply to the new time", off, dir);
        break;
    }
    default:
        snprintf(out, n, "event %u", e->code);
    }
}

struct item {
    int64_t t;
    uint32_t seq;
    int16_t slot; /* -1: gateway */
    int16_t idx;
    bool is_row;
};

static int item_cmp(const void *a, const void *b)
{
    const struct item *x = a, *y = b;
    if (x->t != y->t)
        return x->t < y->t ? -1 : 1;
    return x->seq < y->seq ? -1 : (x->seq > y->seq);
}

static void print_console(void)
{
    int n = s_ngev;
    for (int s = 0; s < SLOTS; s++)
        if (s_w[s].used)
            n += s_w[s].nrows + s_w[s].nevs;
    struct item *items = n ? malloc(n * sizeof *items) : NULL;
    struct text t = {.cap = 512 + (size_t)n * 360};
    char ts[TS_LEN], ts2[TS_LEN], msg[200];
    unsigned dropped = 0;

    if ((n && !items) || !(t.p = malloc(t.cap))) {
        free(items);
        ESP_LOGW(TAG, "no memory to print the report");
        return;
    }
    int k = 0;
    for (int i = 0; i < s_ngev; i++)
        items[k++] = (struct item){s_gev[i].t, s_gev[i].seq, -1, (int16_t)i, false};
    for (int s = 0; s < SLOTS; s++) {
        const struct wdev *w = &s_w[s];
        if (!w->used)
            continue;
        dropped += w->dropped;
        for (int i = 0; i < w->nrows; i++)
            items[k++] = (struct item){w->rows[i].t, w->row_seq[i], (int16_t)s, (int16_t)i, true};
        for (int i = 0; i < w->nevs; i++)
            items[k++] = (struct item){w->evs[i].t, w->evs[i].seq, (int16_t)s, (int16_t)i, false};
    }
    if (n)
        qsort(items, n, sizeof *items, item_cmp);

    format_ts(s_start, ts);
    format_ts(s_end, ts2);
    tprintf(&t, "{\"window_start\":\"%s\",\"window_end\":\"%s\",\"messages\":[", ts, ts2);
    for (int i = 0; i < n; i++) {
        const struct item *it = &items[i];
        const struct wdev *w = it->slot >= 0 ? &s_w[it->slot] : NULL;
        format_ts(it->t, ts);
        tprintf(&t, "%s{\"time\":\"%s\",\"type\":\"%s\",\"device\":", i ? "," : "", ts,
                it->is_row ? "reading" : event_type(w ? w->evs[it->idx].code
                                                      : s_gev[it->idx].code));
        tstr(&t, w ? w->name : NULL);
        tprintf(&t, ",\"address\":");
        tstr(&t, w ? w->address : NULL);
        if (it->is_row) {
            const struct row *r = &w->rows[it->idx];
            tprintf(&t, ",\"readings\":{");
            for (int c = 0; c < w->ncols; c++) {
                const struct kl_meas_def *def = kl_drop_meas_def(w->ids[c]);
                const char *unit;
                int dec;
                double v = convert(def->quantity, (double)r->v[c] / def->divisor, &unit, &dec);
                tprintf(&t, "%s\"%s\":{\"value\":", c ? "," : "", def->key);
                if (r->valid & (1u << c))
                    tprintf(&t, "%.*f", dec, v);
                else
                    tprintf(&t, "null");
                tprintf(&t, ",\"unit\":\"%s\"}", unit);
            }
            tprintf(&t, "}}");
        } else {
            event_text(w ? &w->evs[it->idx] : &s_gev[it->idx], w, msg, sizeof msg);
            tprintf(&t, ",\"message\":");
            tstr(&t, msg);
            tprintf(&t, "}");
        }
    }
    tprintf(&t, "]");
    if (s_gps_on) {
        static const char *st[] = {"no data", "no fix", "2D fix", "3D fix"};
        const struct gps_info *g = &s_gps;
        tprintf(&t, ",\"gps\":{\"state\":\"%s\"", st[g->state & 3]);
        if (g->have_pos) {
            format_ts(g->fix_mono, ts);
            tprintf(&t, ",\"fix_time\":\"%s\",\"latitude\":%.7f,\"longitude\":%.7f", ts,
                    g->lat_e7 / 1e7, g->lon_e7 / 1e7);
            if (g->have_alt)
                tprintf(&t, ",\"altitude_ft\":%ld", (long)g->alt_ft);
            tprintf(&t, ",\"speed_kn\":%.1f", g->speed_dkn / 10.0);
            if (g->course_dd >= 0)
                tprintf(&t, ",\"course_deg\":%.1f", g->course_dd / 10.0);
        }
        tprintf(&t, ",\"satellites_used\":%u,\"satellites_in_view\":%u,"
                "\"satellites_heard\":%u", g->sats_used, g->sats_view, g->sats_heard);
        if (g->hdop_x10)
            tprintf(&t, ",\"hdop\":%.1f", g->hdop_x10 / 10.0);
        tprintf(&t, ",\"time_pulses\":%lu}", (unsigned long)s_gps_pps);
    }
    if (dropped)
        tprintf(&t, ",\"dropped\":%u", dropped);
    tprintf(&t, ",\"free_heap\":%u,\"min_free_heap\":%u,\"largest_free_block\":%u}\n",
            (unsigned)esp_get_free_heap_size(), (unsigned)esp_get_minimum_free_heap_size(),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    free(items);
    if (t.full) {
        ESP_LOGW(TAG, "report too large to print");
        free(t.p);
        return;
    }
    if (xQueueSend(s_printq, &t.p, 0) != pdTRUE) {
        ESP_LOGW(TAG, "console is behind: a report was not printed");
        free(t.p);
    }
}

/* Printing runs in its own task, so a slow console never holds up Bluetooth. */
static void printer_task(void *arg)
{
    char *p;
    for (;;) {
        if (xQueueReceive(s_printq, &p, portMAX_DELAY) != pdTRUE)
            continue;
        fputs(p, stdout);
        fflush(stdout);
        free(p);
    }
}

/* ---------- window end ---------- */

void report_tick(int64_t now)
{
    if (s_realign) {
        s_realign = false;
        window_align();
    }
    int ev = s_clock_event;
    if (ev >= 0) {
        s_clock_event = -1;
        report_event(now, NULL, EV_CLOCK, ev, (now + offset() + S_US / 2) / S_US, 0);
    }
    if (now < s_end)
        return;

    s_gps_on = gps_get(&s_gps);
    s_gps_pps = s_gps.pps - s_gps_pps_prev;
    s_gps_pps_prev = s_gps.pps;

    bool sent = false;
    for (int s = 0; s < SLOTS; s++)
        if (s_w[s].used && (s_w[s].nrows || s_w[s].nevs)) {
            publish_device(&s_w[s]);
            sent = true;
        }
    /* The position goes out every window, with or without a DROP. Not an old one:
     * that would look like a gateway standing still. */
    if (!sent && s_gps_on && s_gps.have_pos && s_gps.state >= GPS_FIX_2D)
        publish_position();
    if (g_cfg.console_json)
        print_console();

    for (int s = 0; s < SLOTS; s++)
        wdev_reset(&s_w[s]);
    s_ngev = 0;
    s_start = s_end;
    window_align();
    if (s_end <= now) { /* fell behind: start afresh */
        s_start = now;
        window_align();
    }
}

void report_init(void)
{
    s_printq = xQueueCreate(2, sizeof(char *));
    xtask_create(printer_task, "report", 3072, NULL, 1, NULL);
    s_start = esp_timer_get_time();
    window_align();
}
