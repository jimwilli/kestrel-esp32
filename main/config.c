#include "config.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "config";
#define NS "kestrel"
#define CFG_VERSION 4

#include <assert.h>
#include <stddef.h>

struct config g_cfg;
static SemaphoreHandle_t s_cfg_lock;

void config_lock(void) { xSemaphoreTake(s_cfg_lock, portMAX_DELAY); }
void config_unlock(void) { xSemaphoreGive(s_cfg_lock); }

/* What is stored: the struct without the certificate pointer. */
struct stored {
    uint32_t version;
    struct config c;
};

/* Version 1: Cloudflare Access fields in place of the headers. */
struct config_v1 {
    bool configured;
    char wifi_ssid[33];
    char wifi_pass[65];
    uint8_t scheme;
    char host[CFG_STR];
    uint16_t port;
    char path[CFG_STR];
    char user[CFG_STR];
    char pass[CFG_STR];
    char client_id[CFG_STR];
    char topic[CFG_STR];
    uint8_t qos;
    uint16_t keepalive;
    char ntp[CFG_STR];
    uint16_t report_s;
    bool console_json;
    char cf_id[CFG_STR + 32];
    char cf_secret[CFG_STR + 32];
    char *ca_pem;
};
struct stored_v1 {
    uint32_t version;
    struct config_v1 c;
};
static_assert(offsetof(struct config_v1, cf_id) == offsetof(struct config, headers),
              "settings before the headers must keep their layout");

/* Version 2: no sample interval. */
struct config_v2 {
    bool configured;
    char wifi_ssid[33];
    char wifi_pass[65];
    uint8_t scheme;
    char host[CFG_STR];
    uint16_t port;
    char path[CFG_STR];
    char user[CFG_STR];
    char pass[CFG_STR];
    char client_id[CFG_STR];
    char topic[CFG_STR];
    uint8_t qos;
    uint16_t keepalive;
    char ntp[CFG_STR];
    uint16_t report_s;
    bool console_json;
    char headers[CFG_HDR_BYTES];
    uint16_t hdr_secret;
    char *ca_pem;
};
struct stored_v2 {
    uint32_t version;
    struct config_v2 c;
};
static_assert(offsetof(struct config_v2, hdr_secret) == offsetof(struct config, hdr_secret) &&
                  offsetof(struct config, sample_s) == offsetof(struct config, hdr_secret) + 2,
              "settings before the sample interval must keep their layout");

/* Version 3 is version 4 up to ota_url: the new settings were appended. */
#define CFG_V3_SIZE offsetof(struct config, ota_url)
static_assert(offsetof(struct config, ota_url) == offsetof(struct config, ca_pem) + sizeof(char *),
              "version 3 settings must be a prefix of version 4");

bool config_header_next(const char **p, const char **name, size_t *name_len, const char **value,
                        size_t *value_len)
{
    const char *s = *p, *colon, *end;
    if (!s || !*s || !(colon = strchr(s, ':')) || !(end = strstr(colon, "\r\n")))
        return false;
    *name = s;
    *name_len = (size_t)(colon - s);
    *value = colon + 1;
    while (**value == ' ')
        (*value)++;
    *value_len = (size_t)(end - *value);
    *p = end + 2;
    return true;
}

const char *gateway_id(void)
{
    static char id[13];
    if (!id[0]) {
        uint8_t mac[6] = {0};
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        snprintf(id, sizeof id, "%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3],
                 mac[4], mac[5]);
    }
    return id;
}

const char *scheme_name(uint8_t s)
{
    static const char *names[SCHEME_COUNT] = {"ws", "wss", "mqtt", "mqtts"};
    return s < SCHEME_COUNT ? names[s] : "ws";
}

bool scheme_is_tls(uint8_t s) { return s == SCHEME_WSS || s == SCHEME_MQTTS; }
bool scheme_is_ws(uint8_t s) { return s == SCHEME_WS || s == SCHEME_WSS; }

uint16_t scheme_default_port(uint8_t s)
{
    switch (s) {
    case SCHEME_WS: return 80;
    case SCHEME_WSS: return 443;
    case SCHEME_MQTTS: return 8883;
    default: return 1883;
    }
}

/* Settings added in version 4, for older saved settings too. */
static void config_v4_defaults(struct config *c)
{
    c->ota_url[0] = c->ota_user[0] = c->ota_pass[0] = '\0';
    c->ota_check_h = 24;
    c->wifi_band = BAND_PREFER_5G;
    c->remote_config = true;
    c->ota_ca_pem = NULL;
}

const char *band_name(uint8_t b)
{
    static const char *names[BAND_COUNT] = {"prefer-5", "2.4", "5"};
    return b < BAND_COUNT ? names[b] : names[0];
}

void config_free(struct config *c)
{
    free(c->ca_pem);
    free(c->ota_ca_pem);
    c->ca_pem = c->ota_ca_pem = NULL;
}

void config_defaults(struct config *c)
{
    config_free(c);
    memset(c, 0, sizeof *c);
    c->scheme = SCHEME_WS;
    c->port = 80;
    strcpy(c->path, "/");
    snprintf(c->client_id, sizeof c->client_id, "kestrel-%s", gateway_id());
    strcpy(c->topic, "kestrel");
    c->qos = 1;
    c->keepalive = 60;
    strcpy(c->ntp, "pool.ntp.org");
    c->report_s = CONFIG_KESTREL_REPORT_INTERVAL_S;
    c->sample_s = CONFIG_KESTREL_SAMPLE_INTERVAL_S;
    c->console_json = true;
    config_v4_defaults(c);
}

static char *load_pem(nvs_handle_t h, const char *key)
{
    size_t n = 0;
    char *p = NULL;
    if (nvs_get_blob(h, key, NULL, &n) == ESP_OK && n > 1 && n <= CFG_CA_MAX + 1 &&
        (p = malloc(n)) && nvs_get_blob(h, key, p, &n) != ESP_OK) {
        free(p);
        p = NULL;
    }
    if (p)
        p[n - 1] = '\0';
    return p;
}

static esp_err_t save_pem(nvs_handle_t h, const char *key, const char *pem)
{
    if (pem && pem[0])
        return nvs_set_blob(h, key, pem, strlen(pem) + 1);
    esp_err_t err = nvs_erase_key(h, key);
    return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
}

void config_load(void)
{
    nvs_handle_t h;
    size_t n = 0;
    bool converted = false;
    union {
        struct stored v3;
        struct stored_v2 v2;
        struct stored_v1 v1;
    } *s = NULL;

    if (!s_cfg_lock)
        s_cfg_lock = xSemaphoreCreateMutex();
    config_defaults(&g_cfg);
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK)
        return; /* nothing saved yet */
    if (nvs_get_blob(h, "cfg", NULL, &n) == ESP_OK && n <= sizeof *s && (s = calloc(1, sizeof *s)) &&
        nvs_get_blob(h, "cfg", s, &n) == ESP_OK) {
        if (n == sizeof s->v3 && s->v3.version == CFG_VERSION) {
            s->v3.c.ca_pem = s->v3.c.ota_ca_pem = NULL;
            g_cfg = s->v3.c;
        } else if (n == sizeof(uint32_t) + CFG_V3_SIZE && s->v3.version == 3) {
            memcpy(&g_cfg, &s->v3.c, CFG_V3_SIZE); /* the rest keeps its defaults */
            g_cfg.ca_pem = NULL;
            ESP_LOGW(TAG, "settings converted from version 3");
            converted = true;
        } else if (n == sizeof s->v2 && s->v2.version == 2) {
            memcpy(&g_cfg, &s->v2.c, offsetof(struct config, sample_s));
            ESP_LOGW(TAG, "settings converted from version 2");
            converted = true;
        } else if (n == sizeof s->v1 && s->v1.version == 1) {
            struct config_v1 *o = &s->v1.c;
            memcpy(&g_cfg, o, offsetof(struct config_v1, cf_id));
            if (o->cf_id[0] && o->cf_secret[0]) {
                snprintf(g_cfg.headers, sizeof g_cfg.headers,
                         "CF-Access-Client-Id: %.*s\r\nCF-Access-Client-Secret: %.*s\r\n",
                         (int)strnlen(o->cf_id, sizeof o->cf_id), o->cf_id,
                         (int)strnlen(o->cf_secret, sizeof o->cf_secret), o->cf_secret);
                g_cfg.hdr_secret = 1u << 1;
            }
            ESP_LOGW(TAG, "settings converted from version 1");
            converted = true;
        } else {
            ESP_LOGW(TAG, "saved settings are from another version; using defaults");
        }
        if (g_cfg.configured) {
            g_cfg.ca_pem = load_pem(h, "ca");
            g_cfg.ota_ca_pem = load_pem(h, "ota_ca");
        }
    } else {
        ESP_LOGW(TAG, "saved settings are missing; using defaults");
    }
    free(s);
    nvs_close(h);
    if (converted && g_cfg.configured && config_save(&g_cfg) != ESP_OK)
        ESP_LOGW(TAG, "converted settings could not be saved");
}

esp_err_t config_save(const struct config *c)
{
    nvs_handle_t h;
    struct stored *s = malloc(sizeof *s); /* too big for some task stacks */
    esp_err_t err;

    if (!s)
        return ESP_ERR_NO_MEM;
    s->version = CFG_VERSION;
    s->c = *c;
    s->c.ca_pem = s->c.ota_ca_pem = NULL;
    s->c.configured = true;
    if ((err = nvs_open(NS, NVS_READWRITE, &h)) != ESP_OK) {
        free(s);
        return err;
    }
    err = nvs_set_blob(h, "cfg", s, sizeof *s);
    free(s);
    if (err == ESP_OK)
        err = save_pem(h, "ca", c->ca_pem);
    if (err == ESP_OK)
        err = save_pem(h, "ota_ca", c->ota_ca_pem);
    if (err == ESP_OK)
        err = nvs_commit(h);
    nvs_close(h);
    return err;
}

/* ---------- checking settings ---------- */

const char *config_header_check(const char *name, const char *value)
{
    static const char *reserved[] = {"Host", "Connection", "Upgrade", "User-Agent",
                                     "Sec-WebSocket-Key", "Sec-WebSocket-Version",
                                     "Sec-WebSocket-Protocol", "Content-Length",
                                     "Transfer-Encoding"};
    static char err[192];

    if (!name[0])
        return "A header has no name.";
    for (const char *s = name; *s; s++)
        if (!isalnum((unsigned char)*s) && !strchr("!#$%&'*+-.^_`|~", *s)) {
            snprintf(err, sizeof err, "Header name \"%.40s\" may only contain letters, digits "
                     "and !#$%%&'*+-.^_`|~ (no spaces).", name);
            return err;
        }
    for (size_t r = 0; r < sizeof reserved / sizeof *reserved; r++)
        if (strcasecmp(name, reserved[r]) == 0) {
            snprintf(err, sizeof err, "The gateway sets the %s header itself.", reserved[r]);
            return err;
        }
    if (!value[0]) {
        snprintf(err, sizeof err, "The header %.40s needs a value.", name);
        return err;
    }
    for (const char *q = value; *q; q++)
        if ((*q < ' ' && *q != '\t') || *q > '~') {
            snprintf(err, sizeof err, "The value of %.40s contains line breaks or characters "
                     "other than plain ASCII.", name);
            return err;
        }
    return NULL;
}

static bool pem_ok(const char *pem)
{
    return !pem || !pem[0] || strstr(pem, "-----BEGIN CERTIFICATE-----");
}

const char *config_validate(struct config *c)
{
    if (!c->wifi_ssid[0])
        return "Choose a Wi-Fi network.";
    if (strnlen(c->wifi_pass, sizeof c->wifi_pass) == sizeof c->wifi_pass ||
        (c->wifi_pass[0] && strlen(c->wifi_pass) < 8))
        return "A Wi-Fi password has 8 to 64 characters.";
    if (c->scheme >= SCHEME_COUNT)
        return "Unknown MQTT protocol.";
    if (c->host[0] && !c->port)
        return "The port must be 1 to 65535.";
    if (!c->port)
        c->port = scheme_default_port(c->scheme);
    if (scheme_is_ws(c->scheme) && c->path[0] != '/') {
        memmove(c->path + 1, c->path, strnlen(c->path, sizeof c->path - 2) + 1);
        c->path[0] = '/';
    }
    if (!c->topic[0] || strpbrk(c->topic, "#+"))
        return "The topic prefix must not be empty or contain # or +.";
    size_t tl = strlen(c->topic);
    if (c->topic[tl - 1] == '/')
        c->topic[tl - 1] = '\0';
    if (c->qos > 1)
        return "QoS must be 0 or 1.";
    if (c->keepalive < 10 || c->keepalive > 3600)
        return "Keep-alive must be 10 to 3600 seconds.";
    if (c->report_s < 10 || c->report_s > 3600)
        return "The report interval must be 10 to 3600 seconds.";
    if (c->sample_s > c->report_s)
        return "The sample interval must be 0 (keep every reading) up to the report interval.";
    if (!pem_ok(c->ca_pem) || !pem_ok(c->ota_ca_pem))
        return "A CA certificate must be in PEM form (-----BEGIN CERTIFICATE-----).";
    if ((c->ca_pem && strlen(c->ca_pem) > CFG_CA_MAX) ||
        (c->ota_ca_pem && strlen(c->ota_ca_pem) > CFG_CA_MAX))
        return "A CA certificate is longer than 8 KB.";
    if (c->ota_url[0] && strncasecmp(c->ota_url, "https://", 8) != 0)
        return "The update manifest URL must start with https://.";
    if (c->ota_check_h > 24 * 30)
        return "Update checks must be at most 720 hours apart (0: only when told).";
    if (c->wifi_band >= BAND_COUNT)
        return "Unknown Wi-Fi band.";

    const char *p = c->headers, *n, *v;
    size_t nl, vl;
    int count = 0;
    while (config_header_next(&p, &n, &nl, &v, &vl)) {
        char name[CFG_STR], value[CFG_HDR_BYTES];
        if (nl >= sizeof name)
            return "A header name is too long.";
        snprintf(name, sizeof name, "%.*s", (int)nl, n);
        snprintf(value, sizeof value, "%.*s", (int)vl, v);
        const char *err = config_header_check(name, value);
        if (err)
            return err;
        if (++count > CFG_HDR_MAX)
            return "At most 10 headers.";
    }
    return NULL;
}

/* ---------- settings on trial ---------- */

static esp_err_t copy_blob(nvs_handle_t h, const char *from, const char *to)
{
    size_t n = 0;
    esp_err_t err = nvs_get_blob(h, from, NULL, &n);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = nvs_erase_key(h, to);
        return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
    }
    if (err != ESP_OK)
        return err;
    void *b = malloc(n ? n : 1);
    if (!b)
        return ESP_ERR_NO_MEM;
    err = nvs_get_blob(h, from, b, &n);
    if (err == ESP_OK)
        err = nvs_set_blob(h, to, b, n);
    free(b);
    return err;
}

static const char *const TRIAL_KEYS[][2] = {{"cfg", "cfg_prev"}, {"ca", "ca_prev"},
                                            {"ota_ca", "ota_ca_prev"}};

esp_err_t config_trial_begin(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK)
        return err;
    uint8_t on = 0;
    /* Already on trial: the settings to go back to are the ones kept then. */
    if (nvs_get_u8(h, "cfg_trial", &on) != ESP_OK || !on)
        for (size_t i = 0; err == ESP_OK && i < sizeof TRIAL_KEYS / sizeof *TRIAL_KEYS; i++)
            err = copy_blob(h, TRIAL_KEYS[i][0], TRIAL_KEYS[i][1]);
    if (err == ESP_OK)
        err = nvs_set_u8(h, "cfg_trial", 1);
    if (err == ESP_OK)
        err = nvs_commit(h);
    nvs_close(h);
    return err;
}

bool config_trial_prev(struct config *out)
{
    nvs_handle_t h;
    struct stored *s = malloc(sizeof *s);
    size_t n = sizeof *s;
    bool ok = false;
    if (!s || nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        free(s);
        return false;
    }
    if (nvs_get_blob(h, "cfg_prev", s, &n) == ESP_OK && n == sizeof *s && s->version == CFG_VERSION) {
        *out = s->c;
        out->ca_pem = load_pem(h, "ca_prev");
        out->ota_ca_pem = NULL;
        ok = true;
    }
    memset(s, 0, sizeof *s); /* passwords */
    free(s);
    nvs_close(h);
    return ok;
}

bool config_trial_pending(void)
{
    nvs_handle_t h;
    uint8_t on = 0;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "cfg_trial", &on);
        nvs_close(h);
    }
    return on;
}

void config_trial_end(bool keep)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK)
        return;
    for (size_t i = 0; i < sizeof TRIAL_KEYS / sizeof *TRIAL_KEYS; i++) {
        if (!keep && copy_blob(h, TRIAL_KEYS[i][1], TRIAL_KEYS[i][0]) != ESP_OK)
            ESP_LOGE(TAG, "earlier settings could not be restored (%s)", TRIAL_KEYS[i][0]);
        nvs_erase_key(h, TRIAL_KEYS[i][1]);
    }
    nvs_erase_key(h, "cfg_trial");
    nvs_commit(h);
    nvs_close(h);
}
