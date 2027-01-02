#include "remote.h"

#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <string.h>
#include <strings.h>

#include "box.h"
#include "cJSON.h"
#include "cache.h"
#include "config.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "net.h"
#include "nvs.h"
#include "ota.h"
#include "sdkconfig.h"

static const char *TAG = "remote";

#define TRIAL_MIN 5
#define TRIAL_US (TRIAL_MIN * 60 * 1000000LL) /* to reach the broker with new settings or firmware */
#define TRIAL_NO_BROKER_US (60 * 1000000LL) /* with no broker set: just keep running */
#define ID_MAX 64

enum {
    EV_CONFIG = REMOTE_CONFIG,
    EV_CMD = REMOTE_CMD,
    EV_CONFIG_RETAINED = REMOTE_CONFIG_RETAINED,
    EV_CONNECTED,
    EV_TRIAL_END,
    EV_REJECT
};

struct item {
    int kind;
    char *data;
    size_t len;
};

static QueueHandle_t s_q;
static esp_timer_handle_t s_trial_timer, s_restart_timer;
static bool s_cfg_trial, s_ota_trial;

static void post(int kind, char *data, size_t len)
{
    struct item it = {kind, data, len};
    if (!s_q || xQueueSend(s_q, &it, 0) != pdTRUE)
        free(data);
}

void remote_message(int kind, char *data, size_t len) { post(kind, data, len); }
void remote_connected(void) { post(EV_CONNECTED, NULL, 0); }
void remote_reject(int kind, const char *why)
{
    post(EV_REJECT, strdup(kind == REMOTE_CONFIG ? "config" : "cmd"), 0);
    ESP_LOGW(TAG, "MQTT %s message not accepted: %s", kind == REMOTE_CONFIG ? "settings" : "command",
             why);
}

/* ---------- replies ---------- */

static void send_json(const char *leaf, cJSON *j, bool retain)
{
    char topic[CFG_STR + 48];
    char *s = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    if (!s)
        return;
    net_gateway_topic(topic, sizeof topic, leaf);
    if (!net_send(topic, s, strlen(s), retain))
        ESP_LOGW(TAG, "%s not sent (broker not connected)", leaf);
    free(s);
}

static cJSON *reply_obj(const char *cmd, const char *id, int ok, const char *state, const char *msg)
{
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "cmd", cmd);
    if (id && id[0])
        cJSON_AddStringToObject(j, "id", id);
    else
        cJSON_AddNullToObject(j, "id");
    if (ok >= 0)
        cJSON_AddBoolToObject(j, "ok", ok);
    if (state)
        cJSON_AddStringToObject(j, "state", state);
    if (msg)
        cJSON_AddStringToObject(j, "message", msg);
    return j;
}

void remote_reply(const char *cmd, const char *id, int ok, const char *state, const char *msg)
{
    send_json("reply", reply_obj(cmd, id, ok, state, msg), false);
}

static void restart_cb(void *arg) { esp_restart(); }

void remote_restart(const char *why)
{
    ESP_LOGW(TAG, "restarting: %s", why);
    cache_save();
    if (!s_restart_timer) {
        const esp_timer_create_args_t a = {.callback = restart_cb, .name = "restart"};
        esp_timer_create(&a, &s_restart_timer);
    }
    esp_timer_start_once(s_restart_timer, 1500 * 1000); /* time for replies to go out */
}

/* ---------- what was done with settings messages (kept in NVS) ---------- */

#define NS_REMOTE "remote"
#define IDS_KEPT 16 /* ids of settings messages acted on: a repeat is ignored */

static char s_ids[IDS_KEPT][ID_MAX + 1];
static uint8_t s_ids_next;

/* The last change, in info (so the command center sees the outcome even if
 * it missed the reply), and its reply if it could not be sent yet. */
static struct last_change {
    char id[ID_MAX + 1];
    char state[16];
    char msg[240];
    uint8_t ok;
    uint8_t pending; /* reply still to send */
} s_last;

static void nv_blob(const char *key, const void *v, size_t n) /* v NULL: erase */
{
    nvs_handle_t h;
    if (nvs_open(NS_REMOTE, NVS_READWRITE, &h) != ESP_OK)
        return;
    if (v)
        nvs_set_blob(h, key, v, n);
    else
        nvs_erase_key(h, key);
    nvs_commit(h);
    nvs_close(h);
}

static bool nv_get(const char *key, void *v, size_t n)
{
    nvs_handle_t h;
    size_t got = n;
    bool ok = false;
    if (nvs_open(NS_REMOTE, NVS_READONLY, &h) == ESP_OK) {
        ok = nvs_get_blob(h, key, v, &got) == ESP_OK && got == n;
        nvs_close(h);
    }
    return ok;
}

static bool id_seen(const char *id)
{
    for (int i = 0; i < IDS_KEPT; i++)
        if (strcmp(s_ids[i], id) == 0)
            return true;
    return false;
}

static void id_remember(const char *id)
{
    snprintf(s_ids[s_ids_next], sizeof s_ids[0], "%s", id);
    s_ids_next = (s_ids_next + 1) % IDS_KEPT;
    nv_blob("ids", s_ids, sizeof s_ids);
    nv_blob("ids_next", &s_ids_next, 1);
}

static void publish_info(void);

/* Records the outcome of a change and replies now, or at the next connection. */
static void config_outcome(const char *id, int ok, const char *state, const char *msg, bool later)
{
    snprintf(s_last.id, sizeof s_last.id, "%s", id ? id : "");
    snprintf(s_last.state, sizeof s_last.state, "%s", state);
    snprintf(s_last.msg, sizeof s_last.msg, "%s", msg ? msg : "");
    s_last.ok = ok;
    s_last.pending = later;
    nv_blob("last", &s_last, sizeof s_last);
    if (!later) {
        remote_reply("config", id, ok, state, msg);
        publish_info();
    }
}

static void send_pending(void)
{
    if (!s_last.pending)
        return;
    remote_reply("config", s_last.id, s_last.ok, s_last.state, s_last.msg);
    s_last.pending = 0;
    nv_blob("last", &s_last, sizeof s_last);
}

/* ---------- settings as JSON ---------- */

struct str_field {
    const char *key;
    size_t off, size;
    bool secret;
};
#define STR(k, f, sec) {k, offsetof(struct config, f), sizeof(((struct config *)0)->f), sec}
static const struct str_field STR_FIELDS[] = {
    STR("wifi_ssid", wifi_ssid, false), STR("wifi_pass", wifi_pass, true),
    STR("host", host, false),           STR("path", path, false),
    STR("user", user, false),           STR("pass", pass, true),
    STR("client_id", client_id, false), STR("topic", topic, false),
    STR("ntp", ntp, false),             STR("ota_url", ota_url, false),
    STR("ota_user", ota_user, false),   STR("ota_pass", ota_pass, true),
};

struct num_field {
    const char *key;
    size_t off;
    uint8_t bytes;
    long min, max;
};
#define NUM(k, f, lo, hi) {k, offsetof(struct config, f), sizeof(((struct config *)0)->f), lo, hi}
static const struct num_field NUM_FIELDS[] = {
    NUM("port", port, 1, 65535),           NUM("qos", qos, 0, 1),
    NUM("keepalive", keepalive, 10, 3600), NUM("report_s", report_s, 10, 3600),
    NUM("sample_s", sample_s, 0, 3600),    NUM("ota_check_h", ota_check_h, 0, 720),
};

struct bool_field {
    const char *key;
    size_t off;
};
static const struct bool_field BOOL_FIELDS[] = {
    {"console_json", offsetof(struct config, console_json)},
    {"remote_config", offsetof(struct config, remote_config)},
};

#define FIELD(c, off) ((char *)(c) + (off))

/* A header whose value is never shown, even if it was saved without the
   secret flag: info is readable by every user of the gateway's topic. */
static bool looks_secret(const char *name)
{
    static const char *const WORDS[] = {"secret", "token", "auth", "password", "key", "cookie"};
    char low[CFG_STR];
    size_t i;
    for (i = 0; name[i] && i < sizeof low - 1; i++)
        low[i] = (char)tolower((unsigned char)name[i]);
    low[i] = '\0';
    for (i = 0; i < sizeof WORDS / sizeof *WORDS; i++)
        if (strstr(low, WORDS[i]))
            return true;
    return false;
}

/* The settings, with passwords and secret header values left out. */
static cJSON *config_json(const struct config *c)
{
    cJSON *j = cJSON_CreateObject();
    char key[32];
    for (size_t i = 0; i < sizeof STR_FIELDS / sizeof *STR_FIELDS; i++) {
        const char *v = FIELD(c, STR_FIELDS[i].off);
        if (STR_FIELDS[i].secret) {
            snprintf(key, sizeof key, "%s_set", STR_FIELDS[i].key);
            cJSON_AddBoolToObject(j, key, v[0] != '\0');
        } else {
            cJSON_AddStringToObject(j, STR_FIELDS[i].key, v);
        }
    }
    for (size_t i = 0; i < sizeof NUM_FIELDS / sizeof *NUM_FIELDS; i++) {
        const char *p = FIELD(c, NUM_FIELDS[i].off);
        long v = NUM_FIELDS[i].bytes == 1 ? *(const uint8_t *)p : *(const uint16_t *)p;
        cJSON_AddNumberToObject(j, NUM_FIELDS[i].key, (double)v);
    }
    for (size_t i = 0; i < sizeof BOOL_FIELDS / sizeof *BOOL_FIELDS; i++)
        cJSON_AddBoolToObject(j, BOOL_FIELDS[i].key, *(const bool *)FIELD(c, BOOL_FIELDS[i].off));
    cJSON_AddStringToObject(j, "scheme", scheme_name(c->scheme));
    cJSON_AddStringToObject(j, "wifi_band", band_name(c->wifi_band));
    cJSON_AddBoolToObject(j, "ca_pem_set", c->ca_pem && c->ca_pem[0]);
    cJSON_AddBoolToObject(j, "ota_ca_pem_set", c->ota_ca_pem && c->ota_ca_pem[0]);
    cJSON *hs = cJSON_AddArrayToObject(j, "headers");
    const char *p = c->headers, *n, *v;
    size_t nl, vl;
    for (int i = 0; config_header_next(&p, &n, &nl, &v, &vl); i++) {
        char name[CFG_STR], value[CFG_HDR_BYTES];
        bool sec = c->hdr_secret >> i & 1;
        snprintf(name, sizeof name, "%.*s", (int)nl, n);
        snprintf(value, sizeof value, "%.*s", (int)vl, v);
        cJSON *h = cJSON_CreateObject();
        cJSON_AddStringToObject(h, "name", name);
        if (sec || looks_secret(name))
            cJSON_AddNullToObject(h, "value");
        else
            cJSON_AddStringToObject(h, "value", value);
        cJSON_AddBoolToObject(h, "secret", sec);
        cJSON_AddItemToArray(hs, h);
    }
    return j;
}

/* The saved value of the secret header name, or NULL. */
static const char *saved_secret(const struct config *c, const char *name, size_t *len)
{
    const char *p = c->headers, *n, *v;
    size_t nl;
    for (int i = 0; config_header_next(&p, &n, &nl, &v, len); i++)
        if ((c->hdr_secret >> i & 1) && nl == strlen(name) && strncasecmp(n, name, nl) == 0)
            return v;
    return NULL;
}

static const char *apply_headers(const cJSON *a, struct config *c)
{
    static char err[96];
    char out[CFG_HDR_BYTES];
    size_t o = 0;
    uint16_t secret = 0;
    int count = 0;
    const cJSON *h;

    if (!cJSON_IsArray(a))
        return "headers must be a list of {\"name\", \"value\", \"secret\"}.";
    out[0] = '\0';
    cJSON_ArrayForEach(h, a) {
        const cJSON *jn = cJSON_GetObjectItemCaseSensitive(h, "name");
        const cJSON *jv = cJSON_GetObjectItemCaseSensitive(h, "value");
        bool sec = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(h, "secret"));
        char value[CFG_HDR_BYTES];
        if (!cJSON_IsString(jn) || (jv && !cJSON_IsString(jv) && !cJSON_IsNull(jv)))
            return "Each header needs a name and a value (strings).";
        if (cJSON_IsString(jv) && jv->valuestring[0]) {
            snprintf(value, sizeof value, "%s", jv->valuestring);
        } else {
            size_t vl;
            const char *keep = saved_secret(&g_cfg, jn->valuestring, &vl);
            if (!keep) {
                snprintf(err, sizeof err, "The header %.40s needs a value.", jn->valuestring);
                return err;
            }
            snprintf(value, sizeof value, "%.*s", (int)vl, keep);
            sec = true;
        }
        const char *e = config_header_check(jn->valuestring, value);
        if (e)
            return e;
        if (count == CFG_HDR_MAX)
            return "At most 10 headers.";
        int w = snprintf(out + o, sizeof out - o, "%s: %s\r\n", jn->valuestring, value);
        if (w < 0 || o + (size_t)w >= sizeof out)
            return "The headers are too long together (1 KB at most).";
        o += (size_t)w;
        if (sec)
            secret |= (uint16_t)(1u << count);
        count++;
    }
    memcpy(c->headers, out, o + 1);
    c->hdr_secret = secret;
    return NULL;
}

static const char *apply_pem(const cJSON *it, char **pem)
{
    if (!cJSON_IsString(it) && !cJSON_IsNull(it))
        return "A CA certificate must be a string (PEM), or empty to use the public ones.";
    free(*pem);
    *pem = NULL;
    if (cJSON_IsString(it) && it->valuestring[0] && !(*pem = strdup(it->valuestring)))
        return "Out of memory.";
    return NULL;
}

const char *remote_apply_json(const cJSON *j, struct config *c)
{
    static char err[96];
    const cJSON *it;

    cJSON_ArrayForEach(it, j) {
        const char *k = it->string;
        bool done = false;
        if (strcmp(k, "id") == 0)
            continue;
        for (size_t i = 0; !done && i < sizeof STR_FIELDS / sizeof *STR_FIELDS; i++) {
            const struct str_field *f = &STR_FIELDS[i];
            if (strcmp(k, f->key) != 0)
                continue;
            if (!cJSON_IsString(it)) {
                snprintf(err, sizeof err, "%s must be a string.", k);
                return err;
            }
            if (strlen(it->valuestring) >= f->size) {
                snprintf(err, sizeof err, "%s is longer than %u characters.", k,
                         (unsigned)f->size - 1);
                return err;
            }
            strcpy(FIELD(c, f->off), it->valuestring);
            done = true;
        }
        for (size_t i = 0; !done && i < sizeof NUM_FIELDS / sizeof *NUM_FIELDS; i++) {
            const struct num_field *f = &NUM_FIELDS[i];
            if (strcmp(k, f->key) != 0)
                continue;
            double v = cJSON_IsNumber(it) ? it->valuedouble : -1e9;
            if (v != (double)(long)v || v < f->min || v > f->max) {
                snprintf(err, sizeof err, "%s must be a whole number from %ld to %ld.", k, f->min,
                         f->max);
                return err;
            }
            if (f->bytes == 1)
                *(uint8_t *)FIELD(c, f->off) = (uint8_t)v;
            else
                *(uint16_t *)FIELD(c, f->off) = (uint16_t)v;
            done = true;
        }
        for (size_t i = 0; !done && i < sizeof BOOL_FIELDS / sizeof *BOOL_FIELDS; i++) {
            if (strcmp(k, BOOL_FIELDS[i].key) != 0)
                continue;
            if (!cJSON_IsBool(it)) {
                snprintf(err, sizeof err, "%s must be true or false.", k);
                return err;
            }
            *(bool *)FIELD(c, BOOL_FIELDS[i].off) = cJSON_IsTrue(it);
            done = true;
        }
        if (done)
            continue;
        const char *e = NULL;
        if (strcmp(k, "scheme") == 0) {
            uint8_t s = SCHEME_COUNT;
            for (uint8_t i = 0; cJSON_IsString(it) && i < SCHEME_COUNT; i++)
                if (strcmp(it->valuestring, scheme_name(i)) == 0)
                    s = i;
            if (s == SCHEME_COUNT)
                return "scheme must be ws, wss, mqtt or mqtts.";
            c->scheme = s;
        } else if (strcmp(k, "wifi_band") == 0) {
            uint8_t b = BAND_COUNT;
            for (uint8_t i = 0; cJSON_IsString(it) && i < BAND_COUNT; i++)
                if (strcmp(it->valuestring, band_name(i)) == 0)
                    b = i;
            if (b == BAND_COUNT)
                return "wifi_band must be prefer-5, 2.4 or 5.";
            c->wifi_band = b;
        } else if (strcmp(k, "headers") == 0) {
            e = apply_headers(it, c);
        } else if (strcmp(k, "ca_pem") == 0) {
            e = apply_pem(it, &c->ca_pem);
        } else if (strcmp(k, "ota_ca_pem") == 0) {
            e = apply_pem(it, &c->ota_ca_pem);
        } else {
            snprintf(err, sizeof err, "Unknown setting \"%.40s\".", k);
            return err;
        }
        if (e)
            return e;
    }
    return NULL;
}

static bool pem_eq(const char *a, const char *b) { return strcmp(a ? a : "", b ? b : "") == 0; }

/* Settings that take effect only after a restart differ. */
static bool needs_restart(const struct config *a, const struct config *b)
{
    return strcmp(a->wifi_ssid, b->wifi_ssid) || strcmp(a->wifi_pass, b->wifi_pass) ||
           a->wifi_band != b->wifi_band || a->scheme != b->scheme || strcmp(a->host, b->host) ||
           a->port != b->port || strcmp(a->path, b->path) || strcmp(a->user, b->user) ||
           strcmp(a->pass, b->pass) || strcmp(a->client_id, b->client_id) ||
           strcmp(a->topic, b->topic) || a->qos != b->qos || a->keepalive != b->keepalive ||
           strcmp(a->ntp, b->ntp) || strcmp(a->headers, b->headers) ||
           a->hdr_secret != b->hdr_secret || !pem_eq(a->ca_pem, b->ca_pem) ||
           a->remote_config != b->remote_config;
}

/* Settings that change at once differ. */
static bool live_differs(const struct config *a, const struct config *b)
{
    return a->report_s != b->report_s || a->sample_s != b->sample_s ||
           a->console_json != b->console_json || strcmp(a->ota_url, b->ota_url) ||
           strcmp(a->ota_user, b->ota_user) || strcmp(a->ota_pass, b->ota_pass) ||
           a->ota_check_h != b->ota_check_h || !pem_eq(a->ota_ca_pem, b->ota_ca_pem);
}

static char *dup_or_null(const char *s) { return s ? strdup(s) : NULL; }

/* A plain message carrying a password or a secret header's value. */
static bool has_secret(const cJSON *j)
{
    static const char *keys[] = {"pass", "wifi_pass", "ota_pass"};
    for (size_t i = 0; i < sizeof keys / sizeof *keys; i++) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(j, keys[i]);
        if (cJSON_IsString(v) && v->valuestring[0])
            return true;
    }
    const cJSON *h, *hs = cJSON_GetObjectItemCaseSensitive(j, "headers");
    cJSON_ArrayForEach(h, hs) {
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(h, "name");
        const cJSON *value = cJSON_GetObjectItemCaseSensitive(h, "value");
        if (cJSON_IsString(value) && value->valuestring[0] &&
            (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(h, "secret")) ||
             (cJSON_IsString(name) && looks_secret(name->valuestring))))
            return true;
    }
    return false;
}

static void handle_config(const char *data, size_t len, bool retained)
{
    char id[ID_MAX + 1] = "";
    cJSON *j = cJSON_ParseWithLength(data, len);
    if (!cJSON_IsObject(j)) {
        cJSON_Delete(j);
        if (!retained) /* a broken retained message would come back at every connection */
            config_outcome(NULL, 0, "rejected", "Not a JSON object.", false);
        return;
    }
    const cJSON *jid = cJSON_GetObjectItemCaseSensitive(j, "id");
    if (cJSON_IsString(jid))
        snprintf(id, sizeof id, "%s", jid->valuestring);
    if (retained && !id[0]) {
        cJSON_Delete(j);
        ESP_LOGW(TAG, "retained settings without an id ignored");
        return;
    }
    /* Retained messages come again at each connection, and the command
       center clears them only after the reply: act on each id once. */
    if (id[0] && id_seen(id)) {
        cJSON_Delete(j);
        ESP_LOGW(TAG, "settings %s already handled", id);
        return;
    }
    if (id[0])
        id_remember(id);

    /* Settings sealed to this gateway's key: {"id": ..., "sealed": {...}} only. */
    const cJSON *sealed = cJSON_GetObjectItemCaseSensitive(j, "sealed");
    if (sealed) {
        char *plain = NULL;
        size_t plen = 0;
        const char *e = cJSON_GetArraySize(j) != (jid ? 2 : 1)
                            ? "A sealed message has only \"id\" and \"sealed\"."
                            : box_open(sealed, id, &plain, &plen);
        cJSON_Delete(j);
        j = e ? NULL : cJSON_ParseWithLength(plain, plen);
        if (plain) {
            memset(plain, 0, plen);
            free(plain);
        }
        if (!e && !cJSON_IsObject(j))
            e = "The sealed settings are not a JSON object.";
        if (e) {
            cJSON_Delete(j);
            ESP_LOGW(TAG, "sealed settings refused: %s", e);
            config_outcome(id, 0, "rejected", e, false);
            return;
        }
        cJSON_DeleteItemFromObjectCaseSensitive(j, "id"); /* the outer id counts */
    } else if (retained && has_secret(j)) {
        /* Retained messages stay on the broker: secrets in them must be sealed. */
        cJSON_Delete(j);
        config_outcome(id, 0, "rejected",
                       "A retained message must seal passwords and secret headers.", false);
        return;
    }

    /* "test_only": try the settings without saving them. */
    cJSON *to = cJSON_DetachItemFromObjectCaseSensitive(j, "test_only");
    bool test_only = cJSON_IsTrue(to);
    if (to && !cJSON_IsBool(to)) {
        cJSON_Delete(to);
        cJSON_Delete(j);
        config_outcome(id, 0, "rejected", "test_only must be true or false.", false);
        return;
    }
    cJSON_Delete(to);

    static struct config c; /* large: not on the stack */
    config_lock();
    c = g_cfg;
    c.ca_pem = dup_or_null(g_cfg.ca_pem);
    c.ota_ca_pem = dup_or_null(g_cfg.ota_ca_pem);
    config_unlock();
    const char *err = remote_apply_json(j, &c);
    cJSON_Delete(j);
    /* Over MQTT the topic prefix is one level: the command center subscribes
       to +/gateway/+/..., which would not match a prefix with a "/". */
    if (!err && strchr(c.topic, '/') && strcmp(c.topic, g_cfg.topic) != 0)
        err = "The topic prefix must be one level (no /).";
    if (!err)
        err = config_validate(&c);
    if (err) {
        ESP_LOGW(TAG, "settings from MQTT refused: %s", err);
        config_outcome(id, 0, "rejected", err, false);
        config_free(&c);
        return;
    }
    if (test_only) {
        static char msg[320];
        ESP_LOGW(TAG, "testing settings from MQTT (the broker connection stops meanwhile)");
        remote_reply("config", id, 1, "testing", "Testing; the gateway is away from the broker "
                     "for up to a minute, and replies when it is back.");
        bool ok = net_test(&c, msg, sizeof msg);
        config_free(&c);
        config_outcome(id, ok, ok ? "test ok" : "test failed", msg, true); /* after reconnecting */
        return;
    }
    bool restart = needs_restart(&c, &g_cfg);
    if (!restart && !live_differs(&c, &g_cfg)) {
        config_outcome(id, 1, "unchanged", "The settings are already so.", false);
        config_free(&c);
        return;
    }
    if (restart && config_trial_begin() != ESP_OK) {
        config_outcome(id, 0, "rejected", "The settings in use could not be kept.", false);
        config_free(&c);
        return;
    }
    if (config_save(&c) != ESP_OK) {
        if (restart)
            config_trial_end(true); /* nothing changed */
        config_outcome(id, 0, "rejected", "The settings could not be saved.", false);
        config_free(&c);
        return;
    }
    if (restart) {
        ESP_LOGW(TAG, "settings changed over MQTT");
        nv_blob("trial_id", id, sizeof id);
        char m[160];
        snprintf(m, sizeof m, "Saved. Restarting with the new settings; if they do not reach the "
                 "broker within %d minutes, the earlier settings come back.", TRIAL_MIN);
        config_outcome(id, 1, "restarting", m, false);
        config_free(&c);
        remote_restart("new settings");
        return;
    }
    /* Only settings that change at once. */
    config_lock();
    g_cfg.report_s = c.report_s;
    g_cfg.sample_s = c.sample_s;
    g_cfg.console_json = c.console_json;
    memcpy(g_cfg.ota_url, c.ota_url, sizeof g_cfg.ota_url);
    memcpy(g_cfg.ota_user, c.ota_user, sizeof g_cfg.ota_user);
    memcpy(g_cfg.ota_pass, c.ota_pass, sizeof g_cfg.ota_pass);
    g_cfg.ota_check_h = c.ota_check_h;
    char *old = g_cfg.ota_ca_pem;
    g_cfg.ota_ca_pem = c.ota_ca_pem;
    c.ota_ca_pem = old;
    config_unlock();
    config_free(&c);
    ESP_LOGW(TAG, "settings changed over MQTT (no restart needed)");
    config_outcome(id, 1, "applied", "Saved and in use.", false);
    ota_settings_changed();
}

/* ---------- information ---------- */

static const char *reset_name(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON: return "power-on";
    case ESP_RST_SW: return "restart";
    case ESP_RST_PANIC: return "crash";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_EXT: return "reset pin";
    default: return "other";
    }
}

static void publish_info(void)
{
    const esp_app_desc_t *d = esp_app_get_description();
    const esp_partition_t *run = esp_ota_get_running_partition();
    cJSON *j = cJSON_CreateObject();
    char s[48];

    cJSON_AddStringToObject(j, "gateway", gateway_id());
    cJSON *fw = cJSON_AddObjectToObject(j, "firmware");
    cJSON_AddStringToObject(fw, "project", d->project_name);
    cJSON_AddStringToObject(fw, "version", d->version);
    cJSON_AddStringToObject(fw, "idf", d->idf_ver);
    snprintf(s, sizeof s, "%s %s", d->date, d->time);
    cJSON_AddStringToObject(fw, "built", s);
    cJSON_AddStringToObject(fw, "chip", CONFIG_IDF_TARGET);
    cJSON_AddStringToObject(fw, "partition", run ? run->label : "?");
    cJSON_AddStringToObject(fw, "update", ota_state_text());
    cJSON_AddNumberToObject(j, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddStringToObject(j, "reset", reset_name(esp_reset_reason()));

    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        cJSON *w = cJSON_AddObjectToObject(j, "wifi");
        cJSON_AddStringToObject(w, "ssid", (const char *)ap.ssid);
        snprintf(s, sizeof s, "%02x:%02x:%02x:%02x:%02x:%02x", ap.bssid[0], ap.bssid[1],
                 ap.bssid[2], ap.bssid[3], ap.bssid[4], ap.bssid[5]);
        cJSON_AddStringToObject(w, "bssid", s);
        cJSON_AddStringToObject(w, "band", ap.primary > 14 ? "5" : "2.4");
        cJSON_AddNumberToObject(w, "channel", ap.primary);
        cJSON_AddNumberToObject(w, "rssi", ap.rssi);
    }
    struct cache_stats cs;
    cache_get_stats(&cs);
    cJSON *ca = cJSON_AddObjectToObject(j, "cache");
    cJSON_AddNumberToObject(ca, "size", cs.size);
    cJSON_AddNumberToObject(ca, "pending", cs.pending);
    cJSON_AddNumberToObject(ca, "dropped", cs.dropped);
    config_lock();
    cJSON_AddItemToObject(j, "config", config_json(&g_cfg));
    box_info(j);
    config_unlock();
    if (s_last.state[0]) {
        cJSON *lc = cJSON_AddObjectToObject(j, "last_change");
        if (s_last.id[0])
            cJSON_AddStringToObject(lc, "id", s_last.id);
        else
            cJSON_AddNullToObject(lc, "id");
        cJSON_AddBoolToObject(lc, "ok", s_last.ok);
        cJSON_AddStringToObject(lc, "state", s_last.state);
        cJSON_AddStringToObject(lc, "message", s_last.msg);
    }
    send_json("info", j, true);
}

/* ---------- commands ---------- */

static void handle_cmd(const char *data, size_t len)
{
    char id[ID_MAX + 1] = "";
    cJSON *j = cJSON_ParseWithLength(data, len);
    const cJSON *jc = cJSON_GetObjectItemCaseSensitive(j, "cmd");
    const cJSON *jid = cJSON_GetObjectItemCaseSensitive(j, "id");
    if (cJSON_IsString(jid))
        snprintf(id, sizeof id, "%s", jid->valuestring);

    /* Settings sealed to this gateway's key: {"id": ..., "sealed": {...}} only. */
    const cJSON *sealed = cJSON_GetObjectItemCaseSensitive(j, "sealed");
    if (sealed) {
        char *plain = NULL;
        size_t plen = 0;
        const char *e = cJSON_GetArraySize(j) != (jid ? 2 : 1)
                            ? "A sealed message has only \"id\" and \"sealed\"."
                            : box_open(sealed, id, &plain, &plen);
        cJSON_Delete(j);
        j = e ? NULL : cJSON_ParseWithLength(plain, plen);
        if (plain) {
            memset(plain, 0, plen);
            free(plain);
        }
        if (!e && !cJSON_IsObject(j))
            e = "The sealed settings are not a JSON object.";
        if (e) {
            cJSON_Delete(j);
            ESP_LOGW(TAG, "sealed settings refused: %s", e);
            remote_reply("config", id, 0, "rejected", e);
            return;
        }
        cJSON_DeleteItemFromObjectCaseSensitive(j, "id"); /* the outer id counts */
    }
    if (!cJSON_IsString(jc)) {
        remote_reply("?", id, 0, "rejected", "Expected {\"cmd\": \"restart\" | \"update\" | "
                     "\"info\" | \"config\"}.");
    } else if (strcmp(jc->valuestring, "restart") == 0) {
        remote_reply("restart", id, 1, "restarting", NULL);
        remote_restart("asked over MQTT");
    } else if (strcmp(jc->valuestring, "update") == 0) {
        ota_request(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "force")), id);
    } else if (strcmp(jc->valuestring, "info") == 0) {
        publish_info();
        remote_reply("info", id, 1, NULL, NULL);
    } else if (strcmp(jc->valuestring, "config") == 0) {
        cJSON *r = reply_obj("config", id, 1, "current", NULL);
        config_lock();
        cJSON_AddItemToObject(r, "config", config_json(&g_cfg));
        config_unlock();
        send_json("reply", r, false);
    } else {
        remote_reply(jc->valuestring, id, 0, "rejected", "Unknown command.");
    }
    cJSON_Delete(j);
}

/* ---------- trials ---------- */

static void trial_cb(void *arg) { post(EV_TRIAL_END, NULL, 0); }

/* Moved to another broker or topic: tell the one left, and clear the
 * gateway's retained status and info there. */
static void farewell(const char *id)
{
    static struct config prev; /* large: not on the stack */
    if (!config_trial_prev(&prev))
        return;
    bool moved = prev.host[0] &&
                 (prev.scheme != g_cfg.scheme || strcmp(prev.host, g_cfg.host) ||
                  prev.port != g_cfg.port || strcmp(prev.path, g_cfg.path) ||
                  strcmp(prev.topic, g_cfg.topic));
    if (moved) {
        char m[400];
        snprintf(m, sizeof m, "Moved to %s://%s:%u%s, topic %s.", scheme_name(g_cfg.scheme),
                 g_cfg.host, g_cfg.port, (g_cfg.scheme == SCHEME_WS || g_cfg.scheme == SCHEME_WSS) ? g_cfg.path : "", g_cfg.topic);
        cJSON *r = reply_obj("config", id, 1, "moved", m);
        char *txt = cJSON_PrintUnformatted(r);
        cJSON_Delete(r);
        if (txt) {
            ESP_LOGW(TAG, "saying farewell to the earlier broker");
            net_farewell(&prev, txt);
            free(txt);
        }
    }
    memset(prev.pass, 0, sizeof prev.pass);
    config_free(&prev);
}

static void trials_keep(void)
{
    if (s_ota_trial) {
        esp_ota_mark_app_valid_cancel_rollback();
        s_ota_trial = false;
        ESP_LOGW(TAG, "firmware %s kept", esp_app_get_description()->version);
        remote_reply("update", NULL, 1, "kept", esp_app_get_description()->version);
    }
    if (s_cfg_trial) {
        char id[ID_MAX + 1] = "";
        nv_get("trial_id", id, sizeof id);
        id[ID_MAX] = '\0';
        s_cfg_trial = false;
        esp_timer_stop(s_trial_timer);
        ESP_LOGW(TAG, "new settings kept");
        config_outcome(id, 1, "kept", "The broker was reached with the new settings.", false);
        farewell(id); /* before the earlier settings are forgotten */
        config_trial_end(true);
        nv_blob("trial_id", NULL, 0);
    }
    esp_timer_stop(s_trial_timer);
}

static void trial_end(void)
{
    if (!s_cfg_trial && !s_ota_trial)
        return;
    if (!g_cfg.host[0]) { /* no broker to reach */
        trials_keep();
        return;
    }
    if (s_cfg_trial) {
        ESP_LOGW(TAG, "broker not reached with the new settings: going back to the earlier ones");
        char id[ID_MAX + 1] = "", m[240];
        nv_get("trial_id", id, sizeof id);
        id[ID_MAX] = '\0';
        const char *why = net_last_error();
        if (why[0])
            snprintf(m, sizeof m, "The new settings did not reach the broker within %d minutes (%s); "
                     "the earlier settings are back.", TRIAL_MIN, why);
        else
            snprintf(m, sizeof m, "The new settings did not reach the broker within %d minutes; "
                     "the earlier settings are back.", TRIAL_MIN);
        config_outcome(id, 0, "reverted", m, true); /* replied on the earlier broker */
        nv_blob("trial_id", NULL, 0);
        config_trial_end(false);
    }
    if (s_ota_trial) {
        ESP_LOGW(TAG, "broker not reached with the new firmware: going back to the earlier one");
        cache_save();
        esp_ota_mark_app_invalid_rollback_and_reboot(); /* restarts */
    }
    cache_save();
    esp_restart();
}

static void remote_task(void *arg)
{
    struct item it;
    for (;;) {
        if (xQueueReceive(s_q, &it, portMAX_DELAY) != pdTRUE)
            continue;
        switch (it.kind) {
        case EV_CONFIG: handle_config(it.data, it.len, false); break;
        case EV_CONFIG_RETAINED: handle_config(it.data, it.len, true); break;
        case EV_CMD: handle_cmd(it.data, it.len); break;
        case EV_CONNECTED:
            trials_keep();
            send_pending();
            publish_info();
            break;
        case EV_TRIAL_END: trial_end(); break;
        case EV_REJECT: remote_reply(it.data ? it.data : "?", NULL, 0, "rejected",
                                     "Message too large."); break;
        }
        free(it.data);
    }
}

void remote_init(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t st;

    s_q = xQueueCreate(8, sizeof(struct item));
    if (nv_get("ids", s_ids, sizeof s_ids)) {
        for (int i = 0; i < IDS_KEPT; i++)
            s_ids[i][ID_MAX] = '\0';
        nv_get("ids_next", &s_ids_next, 1);
        s_ids_next %= IDS_KEPT;
    }
    if (nv_get("last", &s_last, sizeof s_last)) {
        s_last.id[ID_MAX] = s_last.state[sizeof s_last.state - 1] = '\0';
        s_last.msg[sizeof s_last.msg - 1] = '\0';
    } else {
        memset(&s_last, 0, sizeof s_last);
    }
    s_cfg_trial = config_trial_pending();
    s_ota_trial = run && esp_ota_get_state_partition(run, &st) == ESP_OK &&
                  st == ESP_OTA_IMG_PENDING_VERIFY;
    const esp_timer_create_args_t a = {.callback = trial_cb, .name = "trial"};
    esp_timer_create(&a, &s_trial_timer);
    if (s_cfg_trial || s_ota_trial) {
        ESP_LOGW(TAG, "%s%s%s on trial until the broker is reached",
                 s_ota_trial ? "new firmware" : "", s_ota_trial && s_cfg_trial ? " and " : "",
                 s_cfg_trial ? "new settings" : "");
        esp_timer_start_once(s_trial_timer, g_cfg.host[0] ? TRIAL_US : TRIAL_NO_BROKER_US);
    }
    xTaskCreate(remote_task, "remote", 6144, NULL, 3, NULL);
}
