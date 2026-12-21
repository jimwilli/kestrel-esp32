/* Settings kept in NVS, entered through the setup page. */
#ifndef CONFIG_H
#define CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define CFG_STR 65
#define CFG_CA_MAX 8192 /* bytes of PEM */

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
    char cf_id[CFG_STR + 32];     /* Cloudflare Access service token, sent as  */
    char cf_secret[CFG_STR + 32]; /* headers on the WebSocket upgrade; or empty */
    char *ca_pem;        /* CA certificate for wss/mqtts, or NULL for the built-in bundle */
};

/* The settings in use. Changes are saved and take effect after a restart. */
extern struct config g_cfg;

void config_defaults(struct config *c);
void config_load(void);
esp_err_t config_save(const struct config *c);

const char *scheme_name(uint8_t scheme);
bool scheme_is_tls(uint8_t scheme);
bool scheme_is_ws(uint8_t scheme);
uint16_t scheme_default_port(uint8_t scheme);

/* Twelve hex digits of the Wi-Fi station MAC, e.g. "ac276e833538". */
const char *gateway_id(void);

#endif
