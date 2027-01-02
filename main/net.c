#include "net.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "esp_event.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_transport_ws.h"
#include "mqtt_client.h"
#include "cache.h"
#include "remote.h"
#include "report.h"
#include "soc/soc_caps.h"
#include "watch.h"

static const char *TAG = "net";

#define OUTBOX_BYTES (32 * 1024) /* messages waiting for the broker */
#define OUTBOX_MSGS 128
#define PUBACK_TIMEOUT_MS 10000
#define IN_MAX (24 * 1024) /* largest settings message accepted */
#define ROAM_CHECK_US (30 * 60 * 1000000LL) /* look for 5 GHz while on 2.4 GHz */
#define ROAM_5G_MIN_RSSI (-75)
#define RSSI_5G_ADJUST 15 /* a 5 GHz access point this many dB weaker still wins */

#define BIT_GOT_IP BIT0
#define BIT_STA_FAIL BIT1
#define BIT_MQTT_UP BIT2
#define BIT_TEST_UP BIT3
#define BIT_TEST_FAIL BIT4

static EventGroupHandle_t s_ev;
static esp_netif_t *s_sta, *s_ap;
static esp_timer_handle_t s_retry_timer;
static int s_backoff_s = 2;
static volatile bool s_testing;
static volatile int s_last_reason;
static bool s_sntp_started;

static esp_mqtt_client_handle_t s_mqtt;
static char s_status_topic[CFG_STR + 40];
static char s_uri[CFG_STR * 2 + 16];
static TaskHandle_t s_pub_task;
static SemaphoreHandle_t s_puback; /* given on each PUBACK */
static volatile int s_last_acked = -1;
static char s_cmd_topic[CFG_STR + 40], s_set_topic[CFG_STR + 48];
/* A message arriving in parts. */
static char *s_in;
static int s_in_kind;
static esp_timer_handle_t s_roam_timer;
static volatile bool s_roam_scan, s_roaming;
static volatile uint8_t s_channel; /* of the access point joined; 0 when not connected */
static volatile bool s_ap_on;      /* the setup network is open */
static esp_timer_handle_t s_roam_soon;

#define JOIN_PAUSE_MS 10000 /* DROP scanning paused while joining (scan of both bands) */
#define SCAN_PAUSE_MS 15000

/* ---------- outbox ---------- */

struct msg {
    char *topic;
    uint8_t *data;
    size_t len;
};

static SemaphoreHandle_t s_lock;
static struct msg s_box[OUTBOX_MSGS];
static int s_head, s_count;
static size_t s_bytes;
static unsigned s_dropped;

static void box_pop(void)
{
    struct msg *m = &s_box[s_head];
    s_bytes -= m->len + strlen(m->topic);
    free(m->topic);
    free(m->data);
    s_head = (s_head + 1) % OUTBOX_MSGS;
    s_count--;
}

void net_publish(const char *topic, const uint8_t *data, size_t len)
{
    if (!g_cfg.configured || !g_cfg.host[0] || len + strlen(topic) > OUTBOX_BYTES)
        return;
    if (cache_put(topic, data, len)) { /* kept in flash until the broker has it */
        if (s_pub_task)
            xTaskNotifyGive(s_pub_task);
        return;
    }
    struct msg m = {.topic = strdup(topic), .data = malloc(len), .len = len};
    if (!m.topic || !m.data) {
        free(m.topic);
        free(m.data);
        return;
    }
    memcpy(m.data, data, len);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    while (s_count && (s_count == OUTBOX_MSGS || s_bytes + len + strlen(topic) > OUTBOX_BYTES)) {
        box_pop(); /* the oldest goes */
        s_dropped++;
    }
    s_box[(s_head + s_count) % OUTBOX_MSGS] = m;
    s_count++;
    s_bytes += len + strlen(topic);
    xSemaphoreGive(s_lock);
    if (s_pub_task)
        xTaskNotifyGive(s_pub_task);
}

/* Publishes and, with QoS 1, waits for the broker's acknowledgement. */
static bool send_acked(const char *topic, const uint8_t *data, size_t len)
{
    int id = esp_mqtt_client_publish(s_mqtt, topic, (const char *)data, (int)len, g_cfg.qos, 0);
    if (id < 0)
        return false;
    if (g_cfg.qos == 0)
        return true;
    /* The acknowledgement may already have arrived. */
    TickType_t until = xTaskGetTickCount() + pdMS_TO_TICKS(PUBACK_TIMEOUT_MS);
    while (s_last_acked != id) {
        TickType_t now = xTaskGetTickCount();
        if ((int32_t)(until - now) <= 0 || !xSemaphoreTake(s_puback, until - now))
            break;
    }
    return s_last_acked == id;
}

/* Sends the flash cache, oldest first. Returns false if sending stopped. */
static bool send_cache(char *topic, uint8_t *data)
{
    size_t len;
    while ((xEventGroupGetBits(s_ev) & BIT_MQTT_UP) && cache_peek(topic, data, &len)) {
        if (!send_acked(topic, data, len))
            return false;
        cache_consume();
    }
    return true;
}

/* Sends queued messages while the broker is connected. With QoS 1 a message
 * leaves the queue only once the broker has acknowledged it. */
static void publisher_task(void *arg)
{
    char *ctopic = cache_available() ? malloc(RING_TOPIC_MAX + 1) : NULL;
    uint8_t *cdata = ctopic ? malloc(RING_DATA_MAX) : NULL;

    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000));
        if (cdata && !send_cache(ctopic, cdata))
            continue;
        while (xEventGroupGetBits(s_ev) & BIT_MQTT_UP) {
            char *topic;
            uint8_t *data;
            size_t len;

            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (!s_count) {
                xSemaphoreGive(s_lock);
                break;
            }
            /* Copy out, so the queue can change while this is sent. */
            topic = strdup(s_box[s_head].topic);
            len = s_box[s_head].len;
            data = malloc(len);
            if (data)
                memcpy(data, s_box[s_head].data, len);
            xSemaphoreGive(s_lock);
            if (!topic || !data) {
                free(topic);
                free(data);
                break;
            }

            bool ok = send_acked(topic, data, len);
            free(topic);
            free(data);
            if (!ok)
                break; /* try again later */
            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (s_count)
                box_pop();
            xSemaphoreGive(s_lock);
        }
    }
}

/* ---------- the last connection error (for the trial's "reverted" reply) ---------- */

static char s_last_err[160];

static void last_err(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void last_err(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_last_err, sizeof s_last_err, fmt, ap);
    va_end(ap);
}

const char *net_last_error(void) { return s_last_err; }

/* ---------- MQTT ---------- */

static void build_uri(const struct config *c, char *out, size_t n)
{
    snprintf(out, n, "%s://%s:%u%s", scheme_name(c->scheme), c->host, c->port,
             scheme_is_ws(c->scheme) ? (c->path[0] ? c->path : "/") : "");
}

static void fill_mqtt_cfg(const struct config *c, const char *uri, esp_mqtt_client_config_t *m)
{
    memset(m, 0, sizeof *m);
    m->broker.address.uri = uri;
    if (scheme_is_tls(c->scheme)) {
        if (c->ca_pem && c->ca_pem[0])
            m->broker.verification.certificate = c->ca_pem;
        else
            m->broker.verification.crt_bundle_attach = esp_crt_bundle_attach; /* public CAs */
    }
    if (c->user[0])
        m->credentials.username = c->user;
    if (c->pass[0])
        m->credentials.authentication.password = c->pass;
    m->credentials.client_id = c->client_id[0] ? c->client_id : NULL;
    m->session.keepalive = c->keepalive;
    m->network.reconnect_timeout_ms = 10000;
}

/*
 * Extra headers for the WebSocket upgrade (Cloudflare Access). The client
 * creates its transport afresh for each connection attempt and reports
 * MQTT_EVENT_BEFORE_CONNECT just before using it, so they are set then.
 */
static void set_ws_headers(esp_mqtt_client_handle_t client, const struct config *c)
{
    if (!scheme_is_ws(c->scheme) || !c->headers[0])
        return;
    esp_transport_handle_t t = esp_mqtt_client_get_transport(client, (char *)scheme_name(c->scheme));
    if (t)
        esp_transport_ws_set_headers(t, c->headers); /* copied */
}

static void mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_mqtt_event_handle_t e = data;

    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_BEFORE_CONNECT:
        set_ws_headers(e->client, &g_cfg);
        break;
    case MQTT_EVENT_CONNECTED:
        ESP_LOGW(TAG, "MQTT connected to %s (internal RAM free %u, largest block %u)", s_uri,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        s_last_err[0] = '\0';
        esp_mqtt_client_publish(s_mqtt, s_status_topic, "online", 0, 1, 1);
        if (g_cfg.remote_config) {
            esp_mqtt_client_subscribe(s_mqtt, s_set_topic, 1);
            esp_mqtt_client_subscribe(s_mqtt, s_cmd_topic, 1);
        }
        xEventGroupSetBits(s_ev, BIT_MQTT_UP);
        remote_connected();
        if (s_pub_task)
            xTaskNotifyGive(s_pub_task);
        break;
    case MQTT_EVENT_DISCONNECTED:
        if (xEventGroupGetBits(s_ev) & BIT_MQTT_UP)
            ESP_LOGW(TAG, "MQTT disconnected");
        xEventGroupClearBits(s_ev, BIT_MQTT_UP);
        break;
    case MQTT_EVENT_PUBLISHED:
        s_last_acked = e->msg_id;
        xSemaphoreGive(s_puback);
        break;
    case MQTT_EVENT_DATA:
        if (e->current_data_offset == 0) {
            free(s_in);
            s_in = NULL;
            s_in_kind = -1;
            if (e->topic_len == (int)strlen(s_set_topic) &&
                memcmp(e->topic, s_set_topic, e->topic_len) == 0)
                s_in_kind = REMOTE_CONFIG;
            else if (e->topic_len == (int)strlen(s_cmd_topic) &&
                     memcmp(e->topic, s_cmd_topic, e->topic_len) == 0)
                s_in_kind = REMOTE_CMD;
            /* Settings may be retained, for a gateway that is offline when they
               are sent (they carry an id, acted on once); an empty message is
               the command center clearing them. A retained command is an old
               one, not meant for now. */
            if (s_in_kind >= 0 && e->total_data_len == 0)
                s_in_kind = -1;
            else if (s_in_kind == REMOTE_CMD && e->retain)
                ESP_LOGW(TAG, "retained message on %.*s ignored", e->topic_len, e->topic);
            else if (s_in_kind >= 0 && e->total_data_len > IN_MAX)
                remote_reject(s_in_kind, "message too large");
            else if (s_in_kind >= 0) {
                s_in = malloc((size_t)e->total_data_len + 1);
                if (s_in_kind == REMOTE_CONFIG && e->retain)
                    s_in_kind = REMOTE_CONFIG_RETAINED;
            }
        }
        if (s_in && e->current_data_offset + e->data_len <= e->total_data_len) {
            memcpy(s_in + e->current_data_offset, e->data, e->data_len);
            if (e->current_data_offset + e->data_len == e->total_data_len) {
                s_in[e->total_data_len] = '\0';
                remote_message(s_in_kind, s_in, (size_t)e->total_data_len); /* takes it */
                s_in = NULL;
            }
        }
        break;
    case MQTT_EVENT_ERROR:
        if (e->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
            static const char *codes[] = {"", "unacceptable protocol version", "client ID rejected",
                                          "server unavailable", "bad username or password",
                                          "not authorized"};
            int rc = e->error_handle->connect_return_code;
            ESP_LOGW(TAG, "MQTT broker refused the connection: code %d", rc);
            last_err("%s refused the connection: %s", s_uri,
                     rc > 0 && rc < 6 ? codes[rc] : "refused");
        } else if (e->error_handle->esp_tls_last_esp_err || e->error_handle->esp_transport_sock_errno) {
            int en = e->error_handle->esp_transport_sock_errno;
            last_err("could not connect to %s: %s (TLS -0x%04X%s%s)", s_uri,
                     e->error_handle->esp_tls_last_esp_err
                         ? esp_err_to_name(e->error_handle->esp_tls_last_esp_err) : "connection failed",
                     (unsigned)-e->error_handle->esp_tls_stack_err, en ? "; " : "",
                     en ? strerror(en) : "");
        }
        break;
    default:
        break;
    }
}

static void mqtt_start(void)
{
    static esp_mqtt_client_config_t m;

    if (s_mqtt || !g_cfg.host[0])
        return;
    build_uri(&g_cfg, s_uri, sizeof s_uri);
    snprintf(s_status_topic, sizeof s_status_topic, "%s/gateway/%s/status", g_cfg.topic,
             gateway_id());
    snprintf(s_cmd_topic, sizeof s_cmd_topic, "%s/gateway/%s/cmd", g_cfg.topic, gateway_id());
    snprintf(s_set_topic, sizeof s_set_topic, "%s/gateway/%s/config/set", g_cfg.topic,
             gateway_id());
    fill_mqtt_cfg(&g_cfg, s_uri, &m);
    m.session.last_will.topic = s_status_topic;
    m.session.last_will.msg = "offline";
    m.session.last_will.qos = 1;
    m.session.last_will.retain = 1;
    s_mqtt = esp_mqtt_client_init(&m);
    if (!s_mqtt) {
        ESP_LOGE(TAG, "MQTT client could not be created");
        return;
    }
    esp_mqtt_client_register_event(s_mqtt, ESP_EVENT_ANY_ID, mqtt_event, NULL);
    esp_mqtt_client_start(s_mqtt);
}

/* ---------- Wi-Fi ---------- */

static const char *wifi_reason(int r)
{
    switch (r) {
    case WIFI_REASON_AUTH_EXPIRE: return "authentication timed out";
    case WIFI_REASON_ASSOC_LEAVE: return "left the network";
    case WIFI_REASON_NO_AP_FOUND: return "network not found";
    case WIFI_REASON_AUTH_FAIL: return "authentication failed";
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT: return "wrong password?";
    case WIFI_REASON_ASSOC_FAIL: return "association failed";
    case WIFI_REASON_BEACON_TIMEOUT: return "signal lost";
    case WIFI_REASON_CONNECTION_FAIL: return "connection failed";
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        return "network found, but its security does not match (password missing?)";
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        return "network found, but its security is weaker than allowed";
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD: return "signal too weak";
    default: return "disconnected";
    }
}

static void sta_config_apply(const struct config *c)
{
    wifi_config_t w = {0};
    /* Wi-Fi fields are fixed-size and need not end in a zero byte. */
    memcpy(w.sta.ssid, c->wifi_ssid, strnlen(c->wifi_ssid, sizeof w.sta.ssid));
    memcpy(w.sta.password, c->wifi_pass, strnlen(c->wifi_pass, sizeof w.sta.password));
    w.sta.threshold.authmode = c->wifi_pass[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    w.sta.pmf_cfg.capable = true;
    /* Several access points can share the name: scan every channel and join the strongest,
       not the first one heard. */
    w.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    w.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
#if SOC_WIFI_SUPPORT_5G
    /* Prefer 5 GHz, leaving 2.4 GHz air time to Bluetooth. */
    if (c->wifi_band == BAND_PREFER_5G)
        w.sta.threshold.rssi_5g_adjustment = RSSI_5G_ADJUST;
#endif
    esp_wifi_set_config(WIFI_IF_STA, &w);
}

static void band_apply(const struct config *c)
{
#if SOC_WIFI_SUPPORT_5G
    static const wifi_band_mode_t modes[BAND_COUNT] = {
        WIFI_BAND_MODE_AUTO, WIFI_BAND_MODE_2G_ONLY, WIFI_BAND_MODE_5G_ONLY};
    /* The setup network follows the station's channel: on 5 GHz a phone joined on
       2.4 GHz would be cut off, so the station stays on 2.4 GHz while it is open. */
    wifi_band_mode_t m = s_ap_on ? WIFI_BAND_MODE_2G_ONLY
                                 : modes[c->wifi_band < BAND_COUNT ? c->wifi_band : 0];
    wifi_band_mode_t cur;
    if (esp_wifi_get_band_mode(&cur) == ESP_OK && cur == m)
        return;
    esp_err_t e = esp_wifi_set_band_mode(m);
    if (e != ESP_OK)
        ESP_LOGW(TAG, "Wi-Fi band could not be set: %s", esp_err_to_name(e));
#endif
}

static const char *band_of(uint8_t channel) { return channel > 14 ? "5 GHz" : "2.4 GHz"; }

/*
 * Back to 5 GHz: while joined on 2.4 GHz, look now and then for an access
 * point of the same network on 5 GHz, and move to it if its signal is good.
 */
static void roam_cb(void *arg)
{
#if SOC_WIFI_SUPPORT_5G
    if (s_testing || g_cfg.wifi_band != BAND_PREFER_5G || !s_channel || s_channel > 14 ||
        s_roam_scan || s_roaming)
        return;
    wifi_mode_t mode;
    if (esp_wifi_get_mode(&mode) != ESP_OK || mode != WIFI_MODE_STA)
        return; /* the setup network follows the station's channel: leave it be */
    wifi_scan_config_t sc = {.ssid = (uint8_t *)g_cfg.wifi_ssid};
    watch_scan_pause(SCAN_PAUSE_MS);
    if (esp_wifi_scan_start(&sc, false) == ESP_OK)
        s_roam_scan = true;
    else
        watch_scan_pause(0);
#endif
}

static void roam_scan_done(void)
{
    uint16_t n = 0;
    s_roam_scan = false;
    esp_wifi_scan_get_ap_num(&n);
    if (!n || n > 32) {
        esp_wifi_clear_ap_list();
        return;
    }
    wifi_ap_record_t *recs = calloc(n, sizeof *recs);
    if (!recs) {
        esp_wifi_clear_ap_list();
        return;
    }
    int best = -1;
    if (esp_wifi_scan_get_ap_records(&n, recs) == ESP_OK)
        for (int i = 0; i < n; i++)
            if (recs[i].primary > 14 && recs[i].rssi >= ROAM_5G_MIN_RSSI &&
                strcmp((const char *)recs[i].ssid, g_cfg.wifi_ssid) == 0 &&
                (best < 0 || recs[i].rssi > recs[best].rssi))
                best = i;
    if (best >= 0 && s_channel && s_channel <= 14 && !s_testing) {
        wifi_ap_record_t *a = &recs[best];
        ESP_LOGW(TAG, "moving to 5 GHz: access point %02x:%02x:%02x:%02x:%02x:%02x, channel %u, "
                 "%d dBm", a->bssid[0], a->bssid[1], a->bssid[2], a->bssid[3], a->bssid[4],
                 a->bssid[5], a->primary, a->rssi);
        wifi_config_t w;
        esp_wifi_get_config(WIFI_IF_STA, &w);
        memcpy(w.sta.bssid, a->bssid, 6);
        w.sta.bssid_set = true;
        w.sta.channel = a->primary;
        esp_wifi_set_config(WIFI_IF_STA, &w);
        s_roaming = true;
        esp_wifi_disconnect(); /* reconnects to it at once; see wifi_event */
    }
    free(recs);
}

/*
 * Shorter dwell per channel than the defaults (120 ms active, 360 ms
 * passive): with 5 GHz there are about 40 channels, many of them passive
 * (DFS), and Bluetooth takes its share of the radio meanwhile, so a scan
 * took 25 s. The setup network is served between channels.
 */
static void scan_params_apply(void)
{
    wifi_scan_default_params_t p = {
        .scan_time = {.active = {.min = 20, .max = 60}, .passive = 110},
        .home_chan_dwell_time = 30,
    };
    esp_err_t e = esp_wifi_set_scan_parameters(&p);
    if (e != ESP_OK)
        ESP_LOGW(TAG, "scan parameters not set: %s", esp_err_to_name(e));
}

/* Joins with the station settings; DROP scanning gives way meanwhile. */
static esp_err_t join(void)
{
    watch_scan_pause(JOIN_PAUSE_MS);
    return esp_wifi_connect();
}

static void retry_cb(void *arg)
{
    if (!s_testing && g_cfg.configured && g_cfg.wifi_ssid[0])
        join();
}

static void on_time_sync(struct timeval *tv) { clock_set_from_system(); }

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        band_apply(&g_cfg);
        scan_params_apply(); /* needs Wi-Fi started, and before the first scan */
        if (g_cfg.configured && g_cfg.wifi_ssid[0])
            join();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        if (s_roam_scan) {
            watch_scan_pause(0);
            roam_scan_done();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = data;
        bool was_up = xEventGroupGetBits(s_ev) & BIT_GOT_IP;
        s_last_reason = d->reason;
        s_channel = 0;
        watch_scan_pause(0);
        xEventGroupClearBits(s_ev, BIT_GOT_IP);
        xEventGroupSetBits(s_ev, BIT_STA_FAIL);
        if (s_testing)
            return;
        if (s_roaming && d->reason == WIFI_REASON_ASSOC_LEAVE) {
            join(); /* to the 5 GHz access point chosen */
            return;
        }
        if (s_roaming) { /* it did not work: back to the usual settings */
            s_roaming = false;
            sta_config_apply(&g_cfg);
        }
        if (was_up)
            ESP_LOGW(TAG, "Wi-Fi lost: %s (%d)", wifi_reason(d->reason), d->reason);
        else if (d->reason != WIFI_REASON_ASSOC_LEAVE)
            last_err("Wi-Fi: could not join \"%s\": %s (reason %d)", g_cfg.wifi_ssid,
                     wifi_reason(d->reason), d->reason);
        esp_timer_stop(s_retry_timer);
        esp_timer_start_once(s_retry_timer, (uint64_t)s_backoff_s * 1000000);
        if (s_backoff_s < 60)
            s_backoff_s *= 2;
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        xEventGroupSetBits(s_ev, BIT_GOT_IP);
        watch_scan_pause(0);
        s_backoff_s = 2;
        if (s_testing)
            return;
        if (s_roaming) { /* joined the chosen access point; later joins choose afresh */
            s_roaming = false;
            sta_config_apply(&g_cfg);
        }
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            s_channel = ap.primary;
            ESP_LOGW(TAG, "Wi-Fi connected to %s (access point %02x:%02x:%02x:%02x:%02x:%02x, "
                     "%s channel %u, %d dBm), address " IPSTR, g_cfg.wifi_ssid, ap.bssid[0],
                     ap.bssid[1], ap.bssid[2], ap.bssid[3], ap.bssid[4], ap.bssid[5],
                     band_of(ap.primary), ap.primary, ap.rssi, IP2STR(&e->ip_info.ip));
        } else
            ESP_LOGW(TAG, "Wi-Fi connected to %s, address " IPSTR, g_cfg.wifi_ssid,
                     IP2STR(&e->ip_info.ip));
        if (!s_sntp_started && g_cfg.ntp[0]) {
            esp_sntp_config_t sc = ESP_NETIF_SNTP_DEFAULT_CONFIG(g_cfg.ntp);
            sc.sync_cb = on_time_sync;
            if (esp_netif_sntp_init(&sc) == ESP_OK)
                s_sntp_started = true;
        }
        mqtt_start();
    }
}

void net_ap(bool on, const char *ssid, const char *pass)
{
    if (on) {
        wifi_config_t ap = {0};
        ap.ap.ssid_len = (uint8_t)strnlen(ssid, sizeof ap.ap.ssid);
        memcpy(ap.ap.ssid, ssid, ap.ap.ssid_len);
        ap.ap.channel = 1; /* follows the station's channel when it is connected */
        if (pass && strlen(pass) >= 8) {
            strlcpy((char *)ap.ap.password, pass, sizeof ap.ap.password);
            ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
            ap.ap.pairwise_cipher = WIFI_CIPHER_TYPE_CCMP;
        } else {
            ap.ap.authmode = WIFI_AUTH_OPEN;
        }
        ap.ap.max_connection = 4;
        s_ap_on = true;
        esp_wifi_set_mode(WIFI_MODE_APSTA);
        esp_wifi_set_config(WIFI_IF_AP, &ap);
        band_apply(&g_cfg);
    } else {
        s_ap_on = false;
        esp_wifi_set_mode(WIFI_MODE_STA);
        band_apply(&g_cfg);
        esp_timer_start_once(s_roam_soon, 15 * 1000000LL); /* back to 5 GHz if it can */
    }
}

char *net_scan_json(void)
{
    uint16_t n = 20;
    wifi_ap_record_t *recs = calloc(n, sizeof *recs);
    size_t cap = 64 + (size_t)n * 96;
    char *out = malloc(cap);
    size_t o = 0;

    if (!recs || !out) {
        free(recs);
        free(out);
        return NULL;
    }
    o += snprintf(out + o, cap - o, "[");
    /* Back to the setup network's channel between channels, even with Bluetooth on. */
    wifi_scan_config_t sc = {.coex_background_scan = true, .home_chan_dwell_time = 30};
    watch_scan_pause(SCAN_PAUSE_MS);
    esp_err_t se = esp_wifi_scan_start(&sc, true);
    watch_scan_pause(0);
    if (se == ESP_OK && esp_wifi_scan_get_ap_records(&n, recs) == ESP_OK) {
        int listed = 0;
        for (int i = 0; i < n; i++) {
            const char *ssid = (const char *)recs[i].ssid;
            bool dup = !ssid[0];
            for (int j = 0; j < i && !dup; j++)
                dup = strcmp(ssid, (const char *)recs[j].ssid) == 0;
            if (dup)
                continue;
            o += snprintf(out + o, cap - o, "%s{\"ssid\":\"", listed++ ? "," : "");
            for (const char *p = ssid; *p && o + 8 < cap; p++) {
                if (*p == '"' || *p == '\\')
                    out[o++] = '\\';
                if ((unsigned char)*p >= 0x20)
                    out[o++] = *p;
            }
            o += snprintf(out + o, cap - o, "\",\"rssi\":%d,\"secure\":%s}", recs[i].rssi,
                          recs[i].authmode == WIFI_AUTH_OPEN ? "false" : "true");
        }
    }
    snprintf(out + o, cap - o, "]");
    free(recs);
    return out;
}

/* ---------- testing settings ---------- */

static volatile int s_test_code;
static char s_test_detail[160];

static void test_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_mqtt_event_handle_t e = data;
    if (id == MQTT_EVENT_BEFORE_CONNECT) {
        set_ws_headers(e->client, arg);
    } else if (id == MQTT_EVENT_CONNECTED) {
        xEventGroupSetBits(s_ev, BIT_TEST_UP);
    } else if (id == MQTT_EVENT_ERROR) {
        if (e->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
            s_test_code = e->error_handle->connect_return_code;
        } else if (e->error_handle->esp_tls_last_esp_err ||
                   e->error_handle->esp_transport_sock_errno) {
            int en = e->error_handle->esp_transport_sock_errno;
            snprintf(s_test_detail, sizeof s_test_detail,
                     "%s (TLS -0x%04X; socket error %d%s%s; internal RAM free %u KB, largest block %u KB)",
                     e->error_handle->esp_tls_last_esp_err
                         ? esp_err_to_name(e->error_handle->esp_tls_last_esp_err) : "connection failed",
                     (unsigned)-e->error_handle->esp_tls_stack_err, en, en ? ": " : "",
                     en ? strerror(en) : "",
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                     (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));
        }
        xEventGroupSetBits(s_ev, BIT_TEST_FAIL);
    } else if (id == MQTT_EVENT_DISCONNECTED) {
        xEventGroupSetBits(s_ev, BIT_TEST_FAIL);
    }
}

bool net_test(const struct config *c, char *msg, size_t n)
{
    bool ok = false;
    EventBits_t b;

    s_testing = true;
    /* Tell the command center: the gateway drops off the broker during the
       test. "online" is published again when the main client reconnects. */
    if (s_mqtt && (xEventGroupGetBits(s_ev) & BIT_MQTT_UP)) {
        esp_mqtt_client_publish(s_mqtt, s_status_topic, "testing", 0, 1, 1);
        vTaskDelay(pdMS_TO_TICKS(500)); /* let it go out before the stop */
    }
    /* The running client's TLS session would hold some 40 KB of internal RAM
       (TLS stays out of PSRAM, which is not encrypted): stop it during the
       test, so the test's own TLS session has room. Restarted after. */
    bool mqtt_was_running = s_mqtt && esp_mqtt_client_stop(s_mqtt) == ESP_OK;
    esp_timer_stop(s_retry_timer);
    s_roaming = false;
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(500));
    band_apply(c);
    sta_config_apply(c);

    /*
     * Up to three tries in 30 s. A first association often fails on
     * busy or roaming-capable networks, and the disconnect above can be
     * reported late (reason ASSOC_LEAVE), which is not a failure.
     */
    int64_t deadline = esp_timer_get_time() + 30 * 1000000LL;
    int tries = 0, reason = 0;
    bool joined = false;
    while (!joined && tries < 3 && esp_timer_get_time() < deadline) {
        xEventGroupClearBits(s_ev, BIT_GOT_IP | BIT_STA_FAIL);
        esp_err_t e = join();
        if (e != ESP_ERR_WIFI_CONN) /* else the driver is still at the last try: wait for it */
            tries++;
        else if (tries == 0)
            tries = 1;
        if (e != ESP_OK && e != ESP_ERR_WIFI_CONN)
            ESP_LOGW(TAG, "test: connect: %s", esp_err_to_name(e));
        for (;;) {
            int64_t left_ms = (deadline - esp_timer_get_time()) / 1000;
            if (left_ms <= 0)
                break;
            b = xEventGroupWaitBits(s_ev, BIT_GOT_IP | BIT_STA_FAIL, pdTRUE, pdFALSE,
                                    pdMS_TO_TICKS(left_ms));
            if (b & BIT_GOT_IP) {
                joined = true;
                break;
            }
            if (!(b & BIT_STA_FAIL))
                break; /* timed out */
            if (s_last_reason == WIFI_REASON_ASSOC_LEAVE)
                continue; /* our own earlier disconnect */
            reason = s_last_reason;
            ESP_LOGW(TAG, "test: join \"%s\" try %d failed: %s (%d)", c->wifi_ssid, tries,
                     wifi_reason(reason), reason);
            vTaskDelay(pdMS_TO_TICKS(1000));
            break;
        }
    }
    if (joined) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK)
            ESP_LOGW(TAG, "test: joined access point %02x:%02x:%02x:%02x:%02x:%02x, %s channel "
                     "%u, %d dBm", ap.bssid[0], ap.bssid[1], ap.bssid[2], ap.bssid[3], ap.bssid[4],
                     ap.bssid[5], band_of(ap.primary), ap.primary, ap.rssi);
    }
    if (!joined) {
        if (reason)
            snprintf(msg, n, "Wi-Fi: could not join \"%s\" after %d tries: %s (reason %d)%s",
                     c->wifi_ssid, tries, wifi_reason(reason), reason,
                     c->wifi_pass[0] ? "" : ". No Wi-Fi password was entered.");
        else
            snprintf(msg, n, "Wi-Fi: could not join \"%s\" (timed out)", c->wifi_ssid);
        goto restore;
    }
    if (!c->host[0]) {
        snprintf(msg, n, "Wi-Fi joined. No MQTT server is set.");
        ok = true;
        goto restore;
    }

    char uri[sizeof s_uri];
    esp_mqtt_client_config_t m;
    build_uri(c, uri, sizeof uri);
    fill_mqtt_cfg(c, uri, &m);
    m.network.disable_auto_reconnect = true;
    /* The gateway's own client ID (the broker binds each gateway's login to it):
       the running client is stopped during the test, so nothing is taken over. */
    ESP_LOGW(TAG, "test: internal RAM free %u, largest block %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    s_test_code = 0;
    s_test_detail[0] = '\0';
    xEventGroupClearBits(s_ev, BIT_TEST_UP | BIT_TEST_FAIL);
    esp_mqtt_client_handle_t t = esp_mqtt_client_init(&m);
    if (!t) {
        snprintf(msg, n, "Wi-Fi joined. MQTT settings not accepted.");
        goto restore;
    }
    esp_mqtt_client_register_event(t, ESP_EVENT_ANY_ID, test_event, (void *)c);
    esp_mqtt_client_start(t);
    b = xEventGroupWaitBits(s_ev, BIT_TEST_UP | BIT_TEST_FAIL, pdFALSE, pdFALSE,
                            pdMS_TO_TICKS(15000));
    if (b & BIT_TEST_UP) {
        snprintf(msg, n, "Wi-Fi joined and %s accepted the connection.", uri);
        ok = true;
    } else if (s_test_code) {
        static const char *codes[] = {"", "unacceptable protocol version", "client ID rejected",
                                      "server unavailable", "bad username or password",
                                      "not authorized"};
        snprintf(msg, n, "Wi-Fi joined. %s refused the connection: %s.", uri,
                 s_test_code < 6 ? codes[s_test_code] : "refused");
    } else {
        snprintf(msg, n, "Wi-Fi joined. Could not connect to %s%s%s.", uri,
                 s_test_detail[0] ? ": " : "", s_test_detail);
    }
    esp_mqtt_client_stop(t);
    esp_mqtt_client_destroy(t);

restore:
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(300));
    s_testing = false;
    if (g_cfg.configured && g_cfg.wifi_ssid[0]) {
        band_apply(&g_cfg);
        sta_config_apply(&g_cfg);
        join();
    }
    if (mqtt_was_running)
        esp_mqtt_client_start(s_mqtt); /* connects once Wi-Fi is back */
    return ok;
}

/* ---------- start ---------- */

void net_init(void)
{
    s_ev = xEventGroupCreate();
    s_lock = xSemaphoreCreateMutex();
    s_puback = xSemaphoreCreateBinary();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta = esp_netif_create_default_wifi_sta();
    s_ap = esp_netif_create_default_wifi_ap();

    wifi_init_config_t wc = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wc));
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL);
    const esp_timer_create_args_t ra = {.callback = roam_cb, .name = "wifi_5g"};
    esp_timer_create(&ra, &s_roam_timer);
    esp_timer_start_periodic(s_roam_timer, ROAM_CHECK_US);
    const esp_timer_create_args_t rs = {.callback = roam_cb, .name = "wifi_5g_soon"};
    esp_timer_create(&rs, &s_roam_soon);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL);
    const esp_timer_create_args_t ta = {.callback = retry_cb, .name = "wifi_retry"};
    esp_timer_create(&ta, &s_retry_timer);

    esp_wifi_set_mode(WIFI_MODE_STA);
    if (g_cfg.configured)
        sta_config_apply(&g_cfg);
    ESP_ERROR_CHECK(esp_wifi_start());
    xTaskCreate(publisher_task, "mqtt_out", 4096, NULL, 2, &s_pub_task);
}

/* ---------- for the rest of the gateway ---------- */

/*
 * After moving to another broker: connects once to the old one (settings c)
 * to send a reply there and clear the gateway's retained status and info.
 * Stops the running client meanwhile (memory), and restarts it after.
 */
bool net_farewell(const struct config *c, const char *reply)
{
    bool running = s_mqtt && esp_mqtt_client_stop(s_mqtt) == ESP_OK;
    bool ok = false;
    char uri[sizeof s_uri], topic[CFG_STR + 48];
    esp_mqtt_client_config_t m;

    build_uri(c, uri, sizeof uri);
    fill_mqtt_cfg(c, uri, &m);
    m.network.disable_auto_reconnect = true;
    s_test_code = 0;
    s_test_detail[0] = '\0';
    xEventGroupClearBits(s_ev, BIT_TEST_UP | BIT_TEST_FAIL);
    esp_mqtt_client_handle_t t = esp_mqtt_client_init(&m);
    if (t) {
        esp_mqtt_client_register_event(t, ESP_EVENT_ANY_ID, test_event, (void *)c);
        esp_mqtt_client_start(t);
        EventBits_t b = xEventGroupWaitBits(s_ev, BIT_TEST_UP | BIT_TEST_FAIL, pdFALSE, pdFALSE,
                                            pdMS_TO_TICKS(20000));
        if (b & BIT_TEST_UP) {
            snprintf(topic, sizeof topic, "%s/gateway/%s/reply", c->topic, gateway_id());
            ok = esp_mqtt_client_publish(t, topic, reply, 0, 1, 0) >= 0;
            snprintf(topic, sizeof topic, "%s/gateway/%s/status", c->topic, gateway_id());
            esp_mqtt_client_publish(t, topic, "", 0, 1, 1);
            snprintf(topic, sizeof topic, "%s/gateway/%s/info", c->topic, gateway_id());
            esp_mqtt_client_publish(t, topic, "", 0, 1, 1);
            vTaskDelay(pdMS_TO_TICKS(1500)); /* for the broker's acknowledgements */
            esp_mqtt_client_disconnect(t);
        }
        esp_mqtt_client_stop(t);
        esp_mqtt_client_destroy(t);
    }
    ESP_LOGW(TAG, "farewell to %s: %s", uri, ok ? "sent" : "broker not reached");
    if (running)
        esp_mqtt_client_start(s_mqtt);
    return ok;
}

bool net_send(const char *topic, const char *data, size_t len, bool retain)
{
    if (!s_mqtt || !(xEventGroupGetBits(s_ev) & BIT_MQTT_UP))
        return false;
    return esp_mqtt_client_enqueue(s_mqtt, topic, data, (int)len, 1, retain, true) >= 0;
}

bool net_online(void) { return s_ev && (xEventGroupGetBits(s_ev) & BIT_MQTT_UP); }

bool net_sta_ip(char *out, size_t n)
{
    esp_netif_ip_info_t ip;
    if (!net_has_ip() || !s_sta || esp_netif_get_ip_info(s_sta, &ip) != ESP_OK || !ip.ip.addr)
        return false;
    snprintf(out, n, IPSTR, IP2STR(&ip.ip));
    return true;
}

bool net_has_ip(void) { return s_ev && (xEventGroupGetBits(s_ev) & BIT_GOT_IP); }

void net_gateway_topic(char *out, size_t n, const char *leaf)
{
    snprintf(out, n, "%s/gateway/%s/%s", g_cfg.topic, gateway_id(), leaf);
}
