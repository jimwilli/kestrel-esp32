/*
 * Setup mode: a Wi-Fi access point with a settings page.
 *
 * It starts when nothing has been saved yet, or when the BOOT button is held
 * for 3 seconds. It stops 10 minutes after the last request from a signed-in
 * browser, or when settings are saved (the board then restarts with them).
 * DROP watching carries on meanwhile.
 *
 * Each time it starts, it picks a random 8-digit code, shown on the display
 * and the console. The code is the access point's WPA2 password, and the
 * page asks for it before showing anything (also when it is reached over the
 * saved network). Five wrong codes lock sign-in for a minute. The code and
 * the session are forgotten when setup closes.
 */
#include "setup.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "config.h"
#include "driver/gpio.h"
#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "net.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"
#include "xtask.h"

static const char *TAG = "setup";

#define BUTTON_GPIO CONFIG_KESTREL_SETUP_BUTTON_GPIO
#define HOLD_MS 3000
#define IDLE_TIMEOUT_US (10 * 60 * 1000000LL)
#define BODY_MAX (24 * 1024)
#define AP_IP "192.168.4.1"

static SemaphoreHandle_t s_lock;
static httpd_handle_t s_httpd;
static volatile bool s_active, s_dns_run;
static bool s_dns_ext, s_test_ext; /* their stacks are in PSRAM */
static volatile int64_t s_last_use;
static char s_ssid[33];
static char s_code[9];     /* 8 digits: the WPA2 password and the sign-in code */
static char s_session[33]; /* cookie value of signed-in browsers */
static int s_bad_codes;
static int64_t s_locked_until;

#define COOKIE "kestrel_setup"
#define BAD_CODES_MAX 5
#define LOCK_US (60 * 1000000LL)

/* Settings test, run in its own task. */
static struct config s_test_cfg;
static volatile int s_test_state; /* 0 idle, 1 running, 2 done */
static volatile bool s_test_ok;
static char s_test_msg[320];

/* ---------- DNS: every name resolves to the setup page ---------- */

static void dns_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(53)};
    struct timeval tv = {.tv_sec = 1};
    uint8_t buf[512];

    if (sock < 0 || bind(sock, (struct sockaddr *)&addr, sizeof addr) < 0) {
        ESP_LOGW(TAG, "DNS server could not start");
        if (sock >= 0)
            close(sock);
        xtask_exit(s_dns_ext);
        return;
    }
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    while (s_dns_run) {
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        int n = recvfrom(sock, buf, sizeof buf - 16, 0, (struct sockaddr *)&from, &fl);
        if (n < 12 || (buf[2] & 0x80))
            continue; /* timeout, short, or not a query */
        /* Find the end of the first question. */
        int p = 12;
        while (p < n && buf[p])
            p += buf[p] + 1;
        p += 5; /* zero byte, type, class */
        if (p > n || buf[4] != 0 || buf[5] != 1)
            continue;
        uint16_t qtype = (uint16_t)(buf[p - 4] << 8 | buf[p - 3]);
        buf[2] = 0x81; /* response, recursion desired */
        buf[3] = 0x80; /* recursion available, no error */
        buf[6] = 0;
        buf[7] = qtype == 1 ? 1 : 0; /* one answer for A queries */
        buf[8] = buf[9] = buf[10] = buf[11] = 0;
        n = p;
        if (qtype == 1) {
            const uint8_t ans[] = {0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 192, 168, 4, 1};
            memcpy(buf + n, ans, sizeof ans);
            n += sizeof ans;
        }
        sendto(sock, buf, n, 0, (struct sockaddr *)&from, fl);
    }
    close(sock);
    xtask_exit(s_dns_ext);
}

/* ---------- small helpers ---------- */

struct text {
    char *p;
    size_t len, cap;
};

static void tprintf(struct text *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void tprintf(struct text *t, const char *fmt, ...)
{
    va_list ap;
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
        if (!p)
            return;
        t->p = p;
        t->cap = cap;
    }
}

static void html(struct text *t, const char *s)
{
    for (; s && *s; s++) {
        switch (*s) {
        case '&': tprintf(t, "&amp;"); break;
        case '<': tprintf(t, "&lt;"); break;
        case '>': tprintf(t, "&gt;"); break;
        case '"': tprintf(t, "&quot;"); break;
        default: tprintf(t, "%c", *s);
        }
    }
}

/* Text inside a JavaScript string in a <script>: no quote, backslash, < or control. */
static void js(struct text *t, const char *s, size_t n)
{
    for (size_t i = 0; i < n && s[i]; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == '"' || c == '\\' || c == '<' || c == '>' || c == '&')
            tprintf(t, "\\u%04x", c);
        else
            tprintf(t, "%c", c);
    }
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    c = (char)tolower((unsigned char)c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* Value of field name in a form body, decoded. Returns false if absent. */
static bool field(const char *body, const char *name, char *out, size_t n)
{
    size_t nl = strlen(name);
    const char *p = body;

    while (p && *p) {
        if (strncmp(p, name, nl) == 0 && p[nl] == '=') {
            p += nl + 1;
            size_t o = 0;
            while (*p && *p != '&') {
                char c = *p++;
                if (c == '+') {
                    c = ' ';
                } else if (c == '%' && hexval(p[0]) >= 0 && hexval(p[1]) >= 0) {
                    c = (char)(hexval(p[0]) << 4 | hexval(p[1]));
                    p += 2;
                }
                if (c == '\r')
                    continue; /* PEM and text: keep plain newlines */
                if (o + 1 < n)
                    out[o++] = c;
            }
            out[o] = '\0';
            return true;
        }
        p = strchr(p, '&');
        if (p)
            p++;
    }
    if (n)
        out[0] = '\0';
    return false;
}

static void trim(char *s)
{
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1]))
        s[--n] = '\0';
    size_t i = 0;
    while (s[i] && isspace((unsigned char)s[i]))
        i++;
    memmove(s, s + i, n - i + 1);
}

static char *read_body(httpd_req_t *req)
{
    if (req->content_len > BODY_MAX)
        return NULL;
    char *b = malloc(req->content_len + 1);
    size_t got = 0;
    while (b && got < req->content_len) {
        int r = httpd_req_recv(req, b + got, req->content_len - got);
        if (r <= 0) {
            free(b);
            return NULL;
        }
        got += (size_t)r;
    }
    if (b)
        b[got] = '\0';
    return b;
}

/* The saved value of a secret header with this name, or NULL. */
static const char *saved_secret(const struct config *base, const char *name, size_t *len)
{
    const char *p = base->headers, *n, *v;
    size_t nl, vl;
    for (int i = 0; config_header_next(&p, &n, &nl, &v, &vl); i++) {
        if ((base->hdr_secret >> i & 1) && nl == strlen(name) && strncasecmp(n, name, nl) == 0) {
            *len = vl;
            return v;
        }
    }
    return NULL;
}

/*
 * Headers from form fields hn<i> (name), hv<i> (value) and hs<i> (secret).
 * A blank value keeps the saved value of a secret header of the same name.
 */
static const char *form_headers(const char *body, const struct config *base, struct config *c)
{
    static char err[192];
    char key[16], name[CFG_STR], value[CFG_HDR_BYTES];
    char out[CFG_HDR_BYTES];
    size_t o = 0;
    int count = 0;
    uint16_t secret = 0;

    for (int i = 0; i < 2 * CFG_HDR_MAX; i++) {
        snprintf(key, sizeof key, "hn%d", i);
        if (!field(body, key, name, sizeof name))
            continue;
        trim(name);
        snprintf(key, sizeof key, "hv%d", i);
        field(body, key, value, sizeof value);
        trim(value);
        snprintf(key, sizeof key, "hs%d", i);
        char on[8];
        bool sec = field(body, key, on, sizeof on);
        if (!name[0]) {
            if (value[0])
                return "A header has a value but no name.";
            continue; /* empty row */
        }
        const char *herr = config_header_check(name, "x");
        if (herr)
            return herr;
        const char *n, *v, *p = out;
        size_t nl, vl;
        out[o] = '\0';
        while (config_header_next(&p, &n, &nl, &v, &vl))
            if (nl == strlen(name) && strncasecmp(n, name, nl) == 0) {
                snprintf(err, sizeof err, "The header %.40s is listed twice.", name);
                return err;
            }
        if (!value[0]) {
            const char *keep = saved_secret(base, name, &vl);
            if (!keep) {
                snprintf(err, sizeof err, "The header %.40s needs a value.", name);
                return err;
            }
            snprintf(value, sizeof value, "%.*s", (int)vl, keep);
        }
        if ((herr = config_header_check(name, value)))
            return herr;
        if (count == CFG_HDR_MAX)
            return "At most 10 headers.";
        int w = snprintf(out + o, sizeof out - o, "%s: %s\r\n", name, value);
        if (w < 0 || o + (size_t)w >= sizeof out)
            return "The headers are too long together (1 KB at most).";
        o += (size_t)w;
        if (sec)
            secret |= (uint16_t)(1u << count);
        count++;
    }
    memcpy(c->headers, out, o + 1);
    c->headers[o] = '\0';
    c->hdr_secret = secret;
    return NULL;
}

/*
 * Settings from a form, on top of base. Blank passwords keep base's.
 * Returns NULL if they are acceptable, else what is wrong.
 */
static const char *form_to_config(const char *body, const struct config *base, struct config *c)
{
    /* Certificates are public: kept in PSRAM, made on first use, not in
       internal RAM (which TLS needs). */
    static char *ca, *ota_ca;
    if (!ca) ca = heap_caps_malloc(CFG_CA_MAX + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ota_ca) ota_ca = heap_caps_malloc(CFG_CA_MAX + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ca) ca = malloc(CFG_CA_MAX + 1);             /* boards without PSRAM */
    if (!ota_ca) ota_ca = malloc(CFG_CA_MAX + 1);
    if (!ca || !ota_ca) return "Out of memory.";
    char v[CFG_URL];

    *c = *base;
    c->ca_pem = c->ota_ca_pem = NULL;
    field(body, "ssid", c->wifi_ssid, sizeof c->wifi_ssid);
    trim(c->wifi_ssid);
    if (field(body, "wpass", v, sizeof v) && v[0])
        snprintf(c->wifi_pass, sizeof c->wifi_pass, "%.*s", (int)sizeof c->wifi_pass - 1, v);
    if (field(body, "wpass_clear", v, sizeof v))
        c->wifi_pass[0] = '\0';
    field(body, "band", v, sizeof v);
    c->wifi_band = BAND_PREFER_5G;
    for (uint8_t b = 0; b < BAND_COUNT; b++)
        if (strcmp(v, band_name(b)) == 0)
            c->wifi_band = b;
    field(body, "scheme", v, sizeof v);
    c->scheme = SCHEME_WS;
    for (uint8_t s = 0; s < SCHEME_COUNT; s++)
        if (strcmp(v, scheme_name(s)) == 0)
            c->scheme = s;
    field(body, "host", c->host, sizeof c->host);
    trim(c->host);
    field(body, "port", v, sizeof v);
    long port = strtol(v, NULL, 10);
    field(body, "path", c->path, sizeof c->path);
    trim(c->path);
    field(body, "user", c->user, sizeof c->user);
    if (field(body, "mpass", v, sizeof v) && v[0])
        snprintf(c->pass, sizeof c->pass, "%.*s", (int)sizeof c->pass - 1, v);
    if (field(body, "mpass_clear", v, sizeof v))
        c->pass[0] = '\0';
    field(body, "cid", c->client_id, sizeof c->client_id);
    trim(c->client_id);
    field(body, "topic", c->topic, sizeof c->topic);
    trim(c->topic);
    field(body, "qos", v, sizeof v);
    c->qos = v[0] == '0' ? 0 : 1;
    field(body, "keepalive", v, sizeof v);
    long ka = strtol(v, NULL, 10);
    field(body, "ntp", c->ntp, sizeof c->ntp);
    trim(c->ntp);
    field(body, "report", v, sizeof v);
    long rep = strtol(v, NULL, 10);
    field(body, "sample", v, sizeof v);
    long smp = v[0] ? strtol(v, NULL, 10) : 0;
    c->console_json = field(body, "console", v, sizeof v);
    c->remote_config = field(body, "remote", v, sizeof v);
    const char *herr = form_headers(body, base, c);
    field(body, "ca", ca, CFG_CA_MAX + 1);
    trim(ca);
    field(body, "ota_url", c->ota_url, sizeof c->ota_url);
    trim(c->ota_url);
    field(body, "ota_user", c->ota_user, sizeof c->ota_user);
    trim(c->ota_user);
    if (field(body, "ota_pass", v, sizeof v) && v[0])
        snprintf(c->ota_pass, sizeof c->ota_pass, "%.*s", (int)sizeof c->ota_pass - 1, v);
    if (field(body, "ota_pass_clear", v, sizeof v))
        c->ota_pass[0] = '\0';
    field(body, "ota_h", v, sizeof v);
    long oh = v[0] ? strtol(v, NULL, 10) : 0;
    field(body, "ota_ca", ota_ca, CFG_CA_MAX + 1);
    trim(ota_ca);

    if (c->host[0] && (port < 1 || port > 65535))
        return "The port must be 1 to 65535.";
    c->port = (uint16_t)(port > 0 && port <= 65535 ? port : 0);
    c->keepalive = (uint16_t)(ka > 0 && ka < 65536 ? ka : 0);
    c->report_s = (uint16_t)(rep > 0 && rep < 65536 ? rep : 0);
    if (smp < 0 || smp > 3600)
        return "The sample interval must be 0 (keep every reading) up to the report interval.";
    c->sample_s = (uint16_t)smp;
    if (oh < 0 || oh > 65535)
        return "Update checks must be at most 720 hours apart (0: only when told).";
    c->ota_check_h = (uint16_t)oh;
    c->ca_pem = ca[0] ? ca : NULL; /* static: valid until the next form */
    c->ota_ca_pem = ota_ca[0] ? ota_ca : NULL;
    const char *err = config_validate(c);
    return err ? err : herr;
}

/* ---------- sign-in ---------- */

static void random_digits(char *out, int n)
{
    for (int i = 0; i < n; i++) {
        uint32_t r;
        do r = esp_random(); while (r >= 4294967290u); /* no bias: a multiple of 10 */
        out[i] = (char)('0' + r % 10);
    }
    out[n] = '\0';
}

static bool same(const char *a, const char *b, size_t n)
{
    unsigned d = 0;
    for (size_t i = 0; i < n; i++) d |= (unsigned char)a[i] ^ (unsigned char)b[i];
    return d == 0;
}

static bool signed_in(httpd_req_t *req)
{
    char v[40];
    size_t n = sizeof v;
    return s_session[0] && httpd_req_get_cookie_val(req, COOKIE, v, &n) == ESP_OK &&
           strlen(v) == 32 && same(v, s_session, 32);
}

/* ---------- pages ---------- */

static const char PAGE_HEAD[] =
    "<!DOCTYPE html><html><head><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>Kestrel gateway setup</title><style>"
    "body{font-family:system-ui,sans-serif;margin:0 auto;max-width:34em;padding:1em;color:#222}"
    "h1{font-size:1.3em}h2{font-size:1.05em;margin:1.4em 0 .3em;border-bottom:1px solid #ccc}"
    "label{display:block;margin:.6em 0 .15em;font-weight:600}"
    "input,select,textarea{width:100%;box-sizing:border-box;font:inherit;padding:.35em}"
    "input[type=checkbox]{width:auto}.row{display:flex;gap:.6em}.row>*{flex:1}"
    ".small{font-size:.85em;color:#555}button{font:inherit;padding:.5em 1.2em;margin:.8em .5em 0 0}"
    "#result{margin-top:.8em;padding:.5em;display:none;border-radius:4px}"
    ".hdr{border-left:3px solid #ccc;padding-left:.5em;margin:.5em 0}"
    ".hdr label{display:inline;margin-right:1em}.hdr button{margin:.3em 0;padding:.2em .8em}"
    ".ok{background:#e3f4e3}.bad{background:#fbe5e5}textarea{height:7em;font-family:monospace}"
    "</style></head><body>";

static esp_err_t send_page(httpd_req_t *req, struct text *t)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t r = httpd_resp_send(req, t->p, (ssize_t)t->len);
    free(t->p);
    return r;
}

static void input(struct text *t, const char *label, const char *name, const char *type,
                  const char *value, const char *extra)
{
    tprintf(t, "<label for=%s>%s</label><input id=%s name=%s type=%s value=\"", name, label, name,
            name, type);
    html(t, value);
    tprintf(t, "\" %s>", extra ? extra : "");
}

static esp_err_t login_page(httpd_req_t *req, const char *msg)
{
    struct text t = {.cap = 2048};
    if (!(t.p = malloc(t.cap)))
        return httpd_resp_send_500(req);
    tprintf(&t, "%s<h1>Kestrel gateway setup</h1><p class=small>Gateway %s.</p>"
            "<form method=post action=/login><label for=code>Code shown on the gateway's "
            "display</label><input id=code name=code inputmode=numeric autocomplete=off "
            "autofocus maxlength=12><button>Sign in</button></form>",
            PAGE_HEAD, gateway_id());
    if (msg) {
        tprintf(&t, "<p class=bad style='padding:.5em'>");
        html(&t, msg);
        tprintf(&t, "</p>");
    }
    tprintf(&t, "</body></html>");
    return send_page(req, &t);
}

static esp_err_t login_post(httpd_req_t *req)
{
    char body[128] = "", code[16], digits[16];
    int n = httpd_req_recv(req, body, sizeof body - 1);
    body[n > 0 ? n : 0] = '\0';
    int64_t now = esp_timer_get_time();
    if (now < s_locked_until)
        return login_page(req, "Too many wrong codes. Wait a minute and try again.");
    field(body, "code", code, sizeof code);
    size_t d = 0;
    for (const char *c = code; *c && d < 8; c++)
        if (isdigit((unsigned char)*c)) digits[d++] = *c; /* ignore spaces and dashes */
    digits[d] = '\0';
    if (d != 8 || !same(digits, s_code, 8)) {
        if (++s_bad_codes >= BAD_CODES_MAX) {
            s_bad_codes = 0;
            s_locked_until = now + LOCK_US;
            ESP_LOGW(TAG, "%d wrong setup codes: sign-in locked for a minute", BAD_CODES_MAX);
        }
        return login_page(req, "That code is not right.");
    }
    s_bad_codes = 0;
    s_last_use = now;
    char cookie[96];
    snprintf(cookie, sizeof cookie, COOKIE "=%s; Path=/; HttpOnly; SameSite=Strict", s_session);
    httpd_resp_set_hdr(req, "Set-Cookie", cookie);
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    return httpd_resp_send(req, NULL, 0);
}

/* For requests other than the page itself: refuse without a session. */
static esp_err_t refuse(httpd_req_t *req)
{
    httpd_resp_set_status(req, "403 Forbidden");
    return httpd_resp_sendstr(req, "Sign in first (reload the page).");
}

static esp_err_t page_get(httpd_req_t *req)
{
    struct text t = {.cap = 12 * 1024};
    char num[12];

    if (!signed_in(req))
        return login_page(req, NULL);
    s_last_use = esp_timer_get_time();
    if (!(t.p = malloc(t.cap)))
        return httpd_resp_send_500(req);
    tprintf(&t, "%s<h1>Kestrel gateway setup</h1><p class=small>Gateway %s. Settings are saved "
            "on the gateway and used after it restarts.</p><form id=f method=post action=/save>",
            PAGE_HEAD, gateway_id());

    tprintf(&t, "<h2>Wi-Fi</h2>");
    /* A real <select>: Android browsers show a <datalist> only as typing suggestions. */
    tprintf(&t, "<label for=netsel>Network</label><select id=netsel onchange=pick()>");
    if (g_cfg.wifi_ssid[0]) {
        tprintf(&t, "<option value=\"");
        html(&t, g_cfg.wifi_ssid);
        tprintf(&t, "\" selected>");
        html(&t, g_cfg.wifi_ssid);
        tprintf(&t, "</option>");
    }
    tprintf(&t, "<option value=''>Other network (type its name)…</option></select>"
            "<input id=ssid name=ssid type=text maxlength=32 autocomplete=off autocapitalize=off "
            "placeholder='Network name' style='margin-top:.4em%s' value=\"",
            g_cfg.wifi_ssid[0] ? ";display:none" : "");
    html(&t, g_cfg.wifi_ssid);
    tprintf(&t, "\"><button type=button onclick=scan()>Find networks</button>"
            "<span id=scanmsg class=small></span>");
    input(&t, "Password", "wpass", "password", "",
          g_cfg.wifi_pass[0] ? "placeholder='(saved; leave blank to keep)'" : "");
    if (g_cfg.wifi_pass[0])
        tprintf(&t, "<label class=small><input type=checkbox name=wpass_clear> Open network "
                "(remove the saved password)</label>");
#if SOC_WIFI_SUPPORT_5G
    {
        static const char *bands[BAND_COUNT] = {"5 GHz when available, else 2.4 GHz",
                                                "2.4 GHz only", "5 GHz only"};
        tprintf(&t, "<label for=band>Band</label><select id=band name=band>");
        for (uint8_t b = 0; b < BAND_COUNT; b++)
            tprintf(&t, "<option value=%s%s>%s</option>", band_name(b),
                    b == g_cfg.wifi_band ? " selected" : "", bands[b]);
        tprintf(&t, "</select><p class=small>5 GHz leaves the 2.4 GHz band to the DROPs' "
                "Bluetooth.</p>");
    }
#endif

    tprintf(&t, "<h2>MQTT server</h2><div class=row><div><label for=scheme>Protocol</label>"
            "<select id=scheme name=scheme onchange=sch()>");
    for (uint8_t s = 0; s < SCHEME_COUNT; s++)
        tprintf(&t, "<option%s>%s</option>", s == g_cfg.scheme ? " selected" : "",
                scheme_name(s));
    tprintf(&t, "</select></div><div>");
    snprintf(num, sizeof num, "%u", g_cfg.port);
    input(&t, "Port", "port", "number", num, "min=1 max=65535");
    tprintf(&t, "</div></div>");
    input(&t, "Host", "host", "text", g_cfg.host,
          "placeholder='leave blank to only print on the console' autocapitalize=off");
    input(&t, "WebSocket path", "path", "text", g_cfg.path, "");
    input(&t, "Username", "user", "text", g_cfg.user, "autocapitalize=off autocomplete=off");
    input(&t, "Password", "mpass", "password", "",
          g_cfg.pass[0] ? "placeholder='(saved; leave blank to keep)'" : "");
    if (g_cfg.pass[0])
        tprintf(&t, "<label class=small><input type=checkbox name=mpass_clear> No password "
                "(remove the saved one)</label>");
    input(&t, "Client ID", "cid", "text", g_cfg.client_id, "");
    input(&t, "Topic prefix", "topic", "text", g_cfg.topic, "");
    tprintf(&t, "<p class=small>Readings go to <i>prefix</i>/<i>DROP serial number</i>; gateway "
            "status to <i>prefix</i>/gateway/%s/status.</p>", gateway_id());
    tprintf(&t, "<div class=row><div><label for=qos>QoS</label><select id=qos name=qos>"
            "<option%s>0</option><option%s>1</option></select></div><div>",
            g_cfg.qos == 0 ? " selected" : "", g_cfg.qos ? " selected" : "");
    snprintf(num, sizeof num, "%u", g_cfg.keepalive);
    input(&t, "Keep-alive (s)", "keepalive", "number", num, "min=10 max=3600");
    tprintf(&t, "</div></div><label for=ca>CA certificate (PEM, for wss and mqtts)</label>"
            "<textarea id=ca name=ca placeholder='Blank: trust the usual public certificate "
            "authorities. Paste a PEM certificate to trust only that CA (needed for a private "
            "CA).'>");
    html(&t, g_cfg.ca_pem);
    tprintf(&t, "</textarea><input type=file accept='.pem,.crt,.cer' onchange=loadca(this)>");

    tprintf(&t, "<h2>HTTP headers (optional)</h2><p class=small>For ws and wss: sent when the "
            "WebSocket connection opens, for example a Cloudflare Access service token or an "
            "Authorization header. Values marked secret are not shown again; leave one blank to "
            "keep its saved value.</p><div id=hdrs></div>"
            "<button type=button id=hadd onclick=hrow()>Add header</button>"
            "<button type=button onclick=hcf()>Add Cloudflare Access</button>"
            "<noscript><p class=small>Headers need JavaScript.</p></noscript>");
    /* The saved headers, for the script; secret values left out. */
    tprintf(&t, "<script>const H=[");
    {
        const char *p = g_cfg.headers, *n, *v;
        size_t nl, vl;
        for (int i = 0; config_header_next(&p, &n, &nl, &v, &vl); i++) {
            bool sec = g_cfg.hdr_secret >> i & 1;
            tprintf(&t, "%s[\"", i ? "," : "");
            js(&t, n, nl);
            tprintf(&t, "\",\"");
            if (!sec)
                js(&t, v, vl);
            tprintf(&t, "\",%d]", sec);
        }
    }
    tprintf(&t, "];</script>");

    tprintf(&t, "<h2>Firmware updates (optional)</h2><p class=small>The gateway reads a manifest "
            "(JSON: version, url, sha256) from an HTTPS site and installs a newer version. "
            "This firmware is version ");
    html(&t, esp_app_get_description()->version);
    tprintf(&t, ".</p>");
    input(&t, "Manifest URL", "ota_url", "url", g_cfg.ota_url,
          "placeholder='https://… (blank: no updates)' autocapitalize=off");
    tprintf(&t, "<div class=row><div>");
    input(&t, "Username", "ota_user", "text", g_cfg.ota_user, "autocapitalize=off autocomplete=off");
    tprintf(&t, "</div><div>");
    input(&t, "Password", "ota_pass", "password", "",
          g_cfg.ota_pass[0] ? "placeholder='(saved; leave blank to keep)'" : "");
    tprintf(&t, "</div></div>");
    if (g_cfg.ota_pass[0])
        tprintf(&t, "<label class=small><input type=checkbox name=ota_pass_clear> No password "
                "(remove the saved one)</label>");
    snprintf(num, sizeof num, "%u", g_cfg.ota_check_h);
    input(&t, "Check every (hours; 0: only when told over MQTT)", "ota_h", "number", num,
          "min=0 max=720");
    tprintf(&t, "<label for=ota_ca>CA certificate of the update site (PEM)</label>"
            "<textarea id=ota_ca name=ota_ca placeholder='Blank: trust the usual public "
            "certificate authorities.'>");
    html(&t, g_cfg.ota_ca_pem);
    tprintf(&t, "</textarea>");

    tprintf(&t, "<h2>Other</h2>");
    input(&t, "NTP server", "ntp", "text", g_cfg.ntp, "placeholder='blank: use the DROP clock'");
    snprintf(num, sizeof num, "%u", g_cfg.report_s);
    input(&t, "Report interval (s)", "report", "number", num, "min=10 max=3600");
    snprintf(num, sizeof num, "%u", g_cfg.sample_s);
    input(&t, "Sample interval (s)", "sample", "number", num, "min=0 max=3600");
    tprintf(&t, "<p class=small>One DROP reading is kept per sample interval (at whole multiples "
            "of it in UTC); 0 keeps every reading the DROP sends.</p>");
    tprintf(&t, "<label class=small><input type=checkbox name=console%s> Also print reports as "
            "JSON on the USB console</label>", g_cfg.console_json ? " checked" : "");
    tprintf(&t, "<label class=small><input type=checkbox name=remote%s> Accept settings and "
            "commands over MQTT (on <i>prefix</i>/gateway/%s/config/set and …/cmd)</label>",
            g_cfg.remote_config ? " checked" : "", gateway_id());

    tprintf(&t,
            "<button type=button onclick=test()>Test</button><button>Save and restart</button>"
            "<div id=result></div></form><script>"
            "const $=i=>document.getElementById(i);"
            "const dp={ws:80,wss:443,mqtt:1883,mqtts:8883};let last=$('scheme').value;"
            "function sch(){const s=$('scheme').value;if(+$('port').value==dp[last])"
            "$('port').value=dp[s];last=s;$('path').disabled=!s.startsWith('ws');}sch();"
            "function loadca(i){const r=new FileReader();r.onload=()=>$('ca').value=r.result;"
            "r.readAsText(i.files[0]);}"
            "function pick(){const v=$('netsel').value,other=v==='';"
            "$('ssid').style.display=other?'':'none';$('ssid').value=v;if(other)$('ssid').focus();}"
            "function opt(v,t){const o=document.createElement('option');o.value=v;o.textContent=t;"
            "$('netsel').append(o);}"
            "async function scan(){$('scanmsg').textContent=' looking…';try{"
            "const l=await (await fetch('/scan')).json();l.sort((a,b)=>b.rssi-a.rssi);"
            "const cur=$('ssid').value;$('netsel').innerHTML='';"
            "l.forEach(n=>opt(n.ssid,n.ssid+'  ('+n.rssi+' dBm'+(n.secure?'':', open')+')'));"
            "if(cur&&!l.some(n=>n.ssid===cur))opt(cur,cur+'  (not found now)');"
            "opt('','Other network (type its name)…');"
            "$('netsel').value=cur||(l.length?l[0].ssid:'');pick();"
            "$('scanmsg').textContent=' '+l.length+' found';"
            "}catch(e){$('scanmsg').textContent=' scan failed; try again';}}"
            "function hnum(){const r=[...$('hdrs').children];r.forEach((d,i)=>{"
            "const f=d.querySelectorAll('input');f[0].name='hn'+i;f[1].name='hv'+i;"
            "f[2].name='hs'+i;});$('hadd').disabled=r.length>=10;}"
            "function hrow(n='',v='',s=0,saved=0){const d=document.createElement('div');"
            "d.className='hdr';d.innerHTML='<div class=row><input placeholder=Name "
            "autocapitalize=off autocomplete=off><input placeholder=Value autocapitalize=off "
            "autocomplete=off></div><label class=small><input type=checkbox> Secret</label>"
            "<button type=button class=small>Remove</button>';"
            "const f=d.querySelectorAll('input');f[0].value=n;f[1].value=v;f[2].checked=!!s;"
            "const typ=()=>f[1].type=f[2].checked?'password':'text';typ();f[2].onchange=typ;"
            "if(saved)f[1].placeholder='(saved; leave blank to keep)';"
            "d.querySelector('button').onclick=()=>{d.remove();hnum();};"
            "$('hdrs').append(d);hnum();return f;}"
            "function hcf(){hrow('CF-Access-Client-Id')[1].focus();hrow('CF-Access-Client-Secret','',1);}"
            "H.forEach(h=>hrow(h[0],h[1],h[2],h[2]));"
            "function show(ok,m){const r=$('result');r.style.display='block';"
            "r.className=ok?'ok':(ok===false?'bad':'');r.textContent=m;}"
            "async function test(){show(null,'Testing… (up to a minute; this page may lose its "
            "connection briefly)');const b=new URLSearchParams(new FormData($('f')));"
            "let r=await fetch('/test',{method:'POST',body:b});if(!r.ok){show(false,await r.text());"
            "return;}for(;;){await new Promise(z=>setTimeout(z,1500));try{"
            "const s=await (await fetch('/test')).json();if(s.state==2){show(s.ok,s.message);"
            "return;}}catch(e){}}}"
            "</script></body></html>");
    return send_page(req, &t);
}

static esp_err_t message_page(httpd_req_t *req, const char *status, const char *msg, bool back)
{
    struct text t = {.cap = 2048};
    if (!(t.p = malloc(t.cap)))
        return httpd_resp_send_500(req);
    tprintf(&t, "%s<h1>Kestrel gateway setup</h1><p>", PAGE_HEAD);
    html(&t, msg);
    tprintf(&t, "</p>%s</body></html>", back ? "<p><a href=/>Back to the settings</a></p>" : "");
    httpd_resp_set_status(req, status);
    return send_page(req, &t);
}

static void restart_cb(void *arg) { esp_restart(); }

static esp_err_t save_post(httpd_req_t *req)
{
    static struct config c;
    char *body = read_body(req);
    const char *err;

    if (!signed_in(req)) {
        free(body);
        return refuse(req);
    }
    s_last_use = esp_timer_get_time();
    if (!body)
        return message_page(req, "400 Bad Request", "The form was too large.", true);
    err = form_to_config(body, &g_cfg, &c);
    free(body);
    if (err)
        return message_page(req, "400 Bad Request", err, true);
    if (config_save(&c) != ESP_OK)
        return message_page(req, "500 Internal Server Error", "The settings could not be saved.",
                            true);
    ESP_LOGW(TAG, "settings saved; restarting");
    message_page(req, "200 OK", "Saved. The gateway is restarting with the new settings, and "
                 "this setup network will close.", false);
    static esp_timer_handle_t t;
    const esp_timer_create_args_t a = {.callback = restart_cb, .name = "restart"};
    if (!t)
        esp_timer_create(&a, &t);
    esp_timer_start_once(t, 1500 * 1000);
    return ESP_OK;
}

static void test_task(void *arg)
{
    s_test_ok = net_test(&s_test_cfg, s_test_msg, sizeof s_test_msg);
    s_test_state = 2;
    xtask_exit(s_test_ext);
}

static esp_err_t test_post(httpd_req_t *req)
{
    char *body;
    const char *err;

    if (!signed_in(req))
        return refuse(req);
    s_last_use = esp_timer_get_time();
    if (s_test_state == 1) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_sendstr(req, "A test is already running.");
    }
    if (!(body = read_body(req))) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "The form was too large.");
    }
    err = form_to_config(body, &g_cfg, &s_test_cfg);
    free(body);
    if (err) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, err);
    }
    s_test_state = 1;
    if (!xtask_create(test_task, "settings_test", 6144, NULL, 3, &s_test_ext)) {
        s_test_state = 0;
        return httpd_resp_send_500(req);
    }
    return httpd_resp_sendstr(req, "started");
}

static esp_err_t test_get(httpd_req_t *req)
{
    struct text t = {.cap = 256};
    if (!signed_in(req))
        return refuse(req);
    s_last_use = esp_timer_get_time();
    if (!(t.p = malloc(t.cap)))
        return httpd_resp_send_500(req);
    tprintf(&t, "{\"state\":%d,\"ok\":%s,\"message\":\"", s_test_state,
            s_test_ok ? "true" : "false");
    for (const char *p = s_test_msg; *p; p++)
        tprintf(&t, (*p == '"' || *p == '\\') ? "\\%c" : "%c", *p);
    tprintf(&t, "\"}");
    httpd_resp_set_type(req, "application/json");
    esp_err_t r = httpd_resp_send(req, t.p, (ssize_t)t.len);
    free(t.p);
    return r;
}

static esp_err_t scan_get(httpd_req_t *req)
{
    if (!signed_in(req))
        return refuse(req);
    s_last_use = esp_timer_get_time();
    char *j = net_scan_json();
    if (!j)
        return httpd_resp_send_500(req);
    httpd_resp_set_type(req, "application/json");
    esp_err_t r = httpd_resp_sendstr(req, j);
    free(j);
    return r;
}

/*
 * Android checks for internet access with /generate_204. Answering as the
 * internet would ("204 No Content") keeps the phone on this network; a
 * redirect would mark it as needing sign-in, and Android then moves to a
 * saved network that has internet. The page is then opened by hand.
 */
static esp_err_t no_content(httpd_req_t *req)
{
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, NULL, 0);
}

/* Other systems' checks, and any other address: send them to the page. */
static esp_err_t redirect(httpd_req_t *req, httpd_err_code_t err)
{
    struct sockaddr_in6 local;
    socklen_t ll = sizeof local;
    char ip[48] = "";
    int fd = httpd_req_to_sockfd(req);
    if (getsockname(fd, (struct sockaddr *)&local, &ll) == 0)
        inet_ntop(local.sin6_family, local.sin6_family == AF_INET6 ? (void *)&local.sin6_addr
                  : (void *)&((struct sockaddr_in *)&local)->sin_addr, ip, sizeof ip);
    httpd_resp_set_status(req, "302 Found");
    /* The captive portal for the setup network; the page itself otherwise. */
    httpd_resp_set_hdr(req, "Location", strstr(ip, AP_IP) ? "http://" AP_IP "/" : "/");
    return httpd_resp_send(req, NULL, 0);
}

/* ---------- start and stop ---------- */

static void setup_stop_locked(void)
{
    if (!s_active)
        return;
    if (s_httpd) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    s_dns_run = false;
    net_ap(false, NULL, NULL);
    memset(s_code, 0, sizeof s_code);
    memset(s_session, 0, sizeof s_session);
    s_active = false;
    printf("\nSetup network \"%s\" closed.\n", s_ssid);
}

bool setup_active(void) { return s_active; }
const char *setup_ssid(void) { return s_ssid; }
const char *setup_code(void) { return s_code; }

int setup_seconds_left(void)
{
    if (!s_active) return 0;
    int64_t left = IDLE_TIMEOUT_US - (esp_timer_get_time() - s_last_use);
    return left > 0 ? (int)(left / 1000000) : 0;
}

void setup_start(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active) {
        s_last_use = esp_timer_get_time();
        xSemaphoreGive(s_lock);
        return;
    }
    snprintf(s_ssid, sizeof s_ssid, "Kestrel-Setup-%s", gateway_id() + 8);
    random_digits(s_code, 8);
    for (int i = 0; i < 32; i += 8) {
        uint32_t r = esp_random();
        snprintf(s_session + i, 9, "%08lx", (unsigned long)r);
    }
    s_bad_codes = 0;
    s_locked_until = 0;
    net_ap(true, s_ssid, s_code);

    httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
    hc.stack_size = 8192;
    hc.max_uri_handlers = 12;
    hc.lru_purge_enable = true;
    if (httpd_start(&s_httpd, &hc) == ESP_OK) {
        const httpd_uri_t uris[] = {
            {.uri = "/", .method = HTTP_GET, .handler = page_get},
            {.uri = "/login", .method = HTTP_POST, .handler = login_post},
            {.uri = "/save", .method = HTTP_POST, .handler = save_post},
            {.uri = "/test", .method = HTTP_POST, .handler = test_post},
            {.uri = "/test", .method = HTTP_GET, .handler = test_get},
            {.uri = "/scan", .method = HTTP_GET, .handler = scan_get},
            {.uri = "/generate_204", .method = HTTP_GET, .handler = no_content},
            {.uri = "/gen_204", .method = HTTP_GET, .handler = no_content},
            {.uri = "/favicon.ico", .method = HTTP_GET, .handler = no_content},
        };
        for (size_t i = 0; i < sizeof uris / sizeof uris[0]; i++)
            httpd_register_uri_handler(s_httpd, &uris[i]);
        httpd_register_err_handler(s_httpd, HTTPD_404_NOT_FOUND, redirect);
    } else {
        ESP_LOGE(TAG, "web server could not start");
    }
    s_dns_run = true;
    xtask_create(dns_task, "dns", 3072, NULL, 3, &s_dns_ext);
    s_active = true;
    s_last_use = esp_timer_get_time();
    s_test_state = 0;
    ESP_LOGW(TAG, "internal RAM free %u, largest block %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    char sta[16];
    bool on_sta = net_sta_ip(sta, sizeof sta);
    printf("\nSetup: join the Wi-Fi network \"%s\" (password %s) and open http://" AP_IP
           "/%s%s%s, then sign in with the same code. It closes after 10 minutes without "
           "use.\n", s_ssid, s_code, on_sta ? ", or http://" : "", on_sta ? sta : "",
           on_sta ? "/ from the saved network" : "");
    xSemaphoreGive(s_lock);
}

/* Watches the BOOT button and the idle timeout. */
static void setup_task(void *arg)
{
    int held_ms = 0;
    bool fired = false;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(50));
        if (gpio_get_level(BUTTON_GPIO) == 0) {
            held_ms += 50;
            if (held_ms >= HOLD_MS && !fired) {
                fired = true;
                setup_start();
            }
        } else {
            held_ms = 0;
            fired = false;
        }
        if (s_active && s_test_state != 1 &&
            esp_timer_get_time() - s_last_use > IDLE_TIMEOUT_US) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            setup_stop_locked();
            xSemaphoreGive(s_lock);
        }
    }
}

void setup_init(void)
{
    const gpio_config_t io = {
        .pin_bit_mask = 1ULL << BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    s_lock = xSemaphoreCreateMutex();
    gpio_config(&io);
    /* Not-found requests are redirected, and phones drop connections when
     * they leave: neither is worth a warning on the console. */
    esp_log_level_set("httpd_uri", ESP_LOG_ERROR);
    esp_log_level_set("httpd_txrx", ESP_LOG_ERROR);
    xTaskCreate(setup_task, "setup", 3072, NULL, 2, NULL);
    if (!g_cfg.configured)
        setup_start();
}
