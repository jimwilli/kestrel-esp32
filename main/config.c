#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "config";
#define NS "kestrel"
#define CFG_VERSION 3

#include <assert.h>
#include <stddef.h>

struct config g_cfg;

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

void config_defaults(struct config *c)
{
    free(c->ca_pem);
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

    config_defaults(&g_cfg);
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK)
        return; /* nothing saved yet */
    if (nvs_get_blob(h, "cfg", NULL, &n) == ESP_OK && n <= sizeof *s && (s = calloc(1, sizeof *s)) &&
        nvs_get_blob(h, "cfg", s, &n) == ESP_OK) {
        if (n == sizeof s->v3 && s->v3.version == CFG_VERSION) {
            s->v3.c.ca_pem = NULL;
            g_cfg = s->v3.c;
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
        size_t ca = 0;
        if (g_cfg.configured && nvs_get_blob(h, "ca", NULL, &ca) == ESP_OK && ca > 1 &&
            ca <= CFG_CA_MAX + 1) {
            g_cfg.ca_pem = malloc(ca);
            if (g_cfg.ca_pem && nvs_get_blob(h, "ca", g_cfg.ca_pem, &ca) != ESP_OK) {
                free(g_cfg.ca_pem);
                g_cfg.ca_pem = NULL;
            }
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
    s->c.ca_pem = NULL;
    s->c.configured = true;
    if ((err = nvs_open(NS, NVS_READWRITE, &h)) != ESP_OK) {
        free(s);
        return err;
    }
    err = nvs_set_blob(h, "cfg", s, sizeof *s);
    free(s);
    if (err == ESP_OK) {
        if (c->ca_pem && c->ca_pem[0])
            err = nvs_set_blob(h, "ca", c->ca_pem, strlen(c->ca_pem) + 1);
        else if (nvs_erase_key(h, "ca") == ESP_ERR_NVS_NOT_FOUND)
            err = ESP_OK;
    }
    if (err == ESP_OK)
        err = nvs_commit(h);
    nvs_close(h);
    return err;
}
