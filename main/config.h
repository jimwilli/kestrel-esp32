/* Settings kept in NVS, entered through the setup page. */
#ifndef CONFIG_H
#define CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define CFG_STR 65
#define CFG_CA_MAX 8192 /* bytes of PEM */
#define CFG_HDR_MAX 10    /* extra WebSocket headers */
#define CFG_HDR_BYTES 1024 /* their "Name: value\r\n" lines together, with the zero byte */
#define CFG_URL 193

/* Which Wi-Fi band the station uses (the setup access point is on 2.4 GHz). */
enum wifi_band { BAND_PREFER_5G = 0, BAND_2G_ONLY, BAND_5G_ONLY, BAND_COUNT };

enum mqtt_scheme { SCHEME_WS = 0, SCHEME_WSS, SCHEME_MQTT, SCHEME_MQTTS, SCHEME_COUNT };

struct config {
    bool configured; /* saved from the setup page at least once */
    char wifi_ssid[33];
    char wifi_pass[65];
    uint8_t scheme;
    char host[CFG_STR];
    uint16_t port;
    char path[CFG_STR]; /* WebSocket path */
    char user[CFG_STR];
    char pass[CFG_STR];
    char client_id[CFG_STR];
    char topic[CFG_STR]; /* topic prefix */
    uint8_t qos;         /* 0 or 1 */
    uint16_t keepalive;  /* seconds */
    char ntp[CFG_STR];   /* NTP server; empty for none */
    uint16_t report_s;   /* report window */
    bool console_json;   /* also print reports on the console */
    /* Extra headers on the WebSocket upgrade request, as sent: "Name: value\r\n" lines. */
    char headers[CFG_HDR_BYTES];
    uint16_t hdr_secret; /* bit i set: header i's value is not shown on the setup page */
    uint16_t sample_s;   /* keep one DROP reading per this many seconds; 0: all */
    char *ca_pem;        /* CA certificate for wss/mqtts, or NULL for the built-in bundle */
    /* Version 4. New settings go at the end: older saved settings are a prefix of these. */
    char ota_url[CFG_URL]; /* firmware manifest (https); empty: no updates */
    char ota_user[CFG_STR]; /* HTTP basic authentication for the update site */
    char ota_pass[CFG_STR];
    uint16_t ota_check_h;   /* hours between update checks; 0: only when told over MQTT */
    uint8_t wifi_band;      /* enum wifi_band */
    bool remote_config;     /* accept settings and commands over MQTT */
    char *ota_ca_pem;       /* CA for the update site, or NULL for the built-in bundle */
};

/* The settings in use. Changes are saved and take effect after a restart. */
extern struct config g_cfg;

void config_defaults(struct config *c);
void config_load(void);
esp_err_t config_save(const struct config *c);

/* Held while reading or changing settings that change without a restart. */
void config_lock(void);
void config_unlock(void);

/* Frees the certificates of a copy of the settings. */
void config_free(struct config *c);

/*
 * Checks settings and puts them in their usual form (port, path, topic).
 * Returns NULL if they are acceptable, else what is wrong.
 */
const char *config_validate(struct config *c);

/* Checks an extra WebSocket header. Returns NULL if acceptable, else why not. */
const char *config_header_check(const char *name, const char *value);

const char *band_name(uint8_t band);

/*
 * Settings changed over MQTT are on trial: config_trial_begin() keeps the
 * settings in use before the new ones are saved. If the gateway does not
 * reach the broker with the new ones, config_trial_end(false) brings the
 * old ones back; config_trial_end(true) keeps the new ones.
 */
esp_err_t config_trial_begin(void);
bool config_trial_pending(void);
/* The settings kept when the trial began (free with config_free). */
bool config_trial_prev(struct config *out);
void config_trial_end(bool keep);

const char *scheme_name(uint8_t scheme);
bool scheme_is_tls(uint8_t scheme);
bool scheme_is_ws(uint8_t scheme);
uint16_t scheme_default_port(uint8_t scheme);

/*
 * Steps through c->headers: *p starts at c->headers. Sets the name and value
 * (not zero-terminated) of the next header. Returns false at the end.
 */
bool config_header_next(const char **p, const char **name, size_t *name_len, const char **value,
                        size_t *value_len);

/* Twelve hex digits of the Wi-Fi station MAC, e.g. "ac276e833538". */
const char *gateway_id(void);

#endif
