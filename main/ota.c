#include "ota.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "config.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "net.h"
#include "psa/crypto.h"
#include "remote.h"
#include "sdkconfig.h"

static const char *TAG = "ota";

#define FIRST_CHECK_US (5 * 60 * 1000000LL) /* after starting */
#define SOON_US (60 * 1000000LL)            /* after the settings change */
#define HOUR_US (3600 * 1000000LL)
#define MANIFEST_MAX 4096
#define CHUNK 4096
#define HEAD_LEN (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + \
                  sizeof(esp_app_desc_t))

static TaskHandle_t s_task;
static volatile bool s_requested, s_force, s_busy;
static char s_req_id[65];
static char s_state[120] = "not checked";
static int64_t s_next_us; /* next scheduled check; 0: none */

/* What one check is working with. */
struct run {
    char url[CFG_URL], user[CFG_STR], pass[CFG_STR];
    char *ca;
    const char *id; /* request id; NULL for a scheduled check */
};

static void say(const struct run *r, int ok, const char *state, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
static void say(const struct run *r, int ok, const char *state, const char *fmt, ...)
{
    char msg[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (ok == 0 || strcmp(state, "installed") == 0 || strcmp(state, "up to date") == 0)
        snprintf(s_state, sizeof s_state, "%.16s: %.100s", state, msg);
    if (ok == 0)
        ESP_LOGW(TAG, "update %s: %s", state, msg);
    else
        ESP_LOGW(TAG, "update: %s", msg);
    /* A scheduled check reports only what it did or what went wrong. */
    if (r->id || ok == 0 || strcmp(state, "installed") == 0 || strcmp(state, "downloading") == 0)
        remote_reply("update", r->id, ok, state, msg);
}

static esp_http_client_handle_t client_for(const struct run *r, const char *url, bool creds)
{
    esp_http_client_config_t hc = {
        .url = url,
        .timeout_ms = 20000,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .disable_auto_redirect = true, /* credentials must not follow to another site */
    };
    if (creds && r->user[0]) {
        hc.username = r->user;
        hc.password = r->pass;
        hc.auth_type = HTTP_AUTH_TYPE_BASIC;
    }
    if (r->ca)
        hc.cert_pem = r->ca;
    else
        hc.crt_bundle_attach = esp_crt_bundle_attach;
    return esp_http_client_init(&hc);
}

/* Opens url for reading. Returns the client, or NULL with why in err. */
static esp_http_client_handle_t open_url(const struct run *r, const char *url, bool creds,
                                         int64_t *len, char *err, size_t n)
{
    esp_http_client_handle_t c = client_for(r, url, creds);
    if (!c) {
        snprintf(err, n, "cannot use %s", url);
        return NULL;
    }
    esp_err_t e = esp_http_client_open(c, 0);
    if (e != ESP_OK) {
        snprintf(err, n, "could not connect to %s: %s", url, esp_err_to_name(e));
        esp_http_client_cleanup(c);
        return NULL;
    }
    *len = esp_http_client_fetch_headers(c);
    int st = esp_http_client_get_status_code(c);
    if (st == 200)
        return c;
    if (st == 401 || st == 403)
        snprintf(err, n, "%s refused the username or password (HTTP %d)", url, st);
    else if (st >= 300 && st < 400)
        snprintf(err, n, "%s redirects elsewhere (HTTP %d); give the final URL", url, st);
    else
        snprintf(err, n, "%s answered HTTP %d", url, st);
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return NULL;
}

/* Where "scheme://host[:port]" ends in url. */
static size_t origin_len(const char *url)
{
    const char *h = strstr(url, "://");
    if (!h)
        return 0;
    h += 3;
    return (size_t)(h + strcspn(h, "/?#") - url);
}

/* ref, which may be relative, against the manifest's URL. */
static bool resolve(const char *base, const char *ref, char *out, size_t n)
{
    int w;
    if (strstr(ref, "://")) {
        w = snprintf(out, n, "%s", ref);
    } else if (ref[0] == '/') {
        w = snprintf(out, n, "%.*s%s", (int)origin_len(base), base, ref);
    } else {
        size_t o = origin_len(base), end = o + strcspn(base + o, "?#");
        while (end > o && base[end - 1] != '/')
            end--;
        w = end > o ? snprintf(out, n, "%.*s%s", (int)end, base, ref)
                    : snprintf(out, n, "%.*s/%s", (int)o, base, ref);
    }
    return w > 0 && (size_t)w < n;
}

static bool same_origin(const char *a, const char *b)
{
    size_t la = origin_len(a), lb = origin_len(b);
    return la && la == lb && strncasecmp(a, b, la) == 0;
}

static bool is_hex64(const char *s)
{
    for (int i = 0; i < 64; i++)
        if (!s[i] || !strchr("0123456789abcdefABCDEF", s[i]))
            return false;
    return s[64] == '\0';
}

static void install(const struct run *r, const char *version, const char *img_url,
                    const char *sha_hex)
{
    char err[200];
    int64_t len = -1;
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) {
        say(r, 0, "failed", "this firmware has no second app slot");
        return;
    }
    say(r, 1, "downloading", "downloading %s from %s", version, img_url);
    esp_http_client_handle_t c = open_url(r, img_url, same_origin(img_url, r->url), &len, err,
                                          sizeof err);
    if (!c) {
        say(r, 0, "failed", "%s", err);
        return;
    }
    if (len > (int64_t)part->size) {
        say(r, 0, "failed", "the image (%lld bytes) is larger than the app slot (%lu bytes)",
            (long long)len, (unsigned long)part->size);
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        return;
    }

    uint8_t *buf = malloc(CHUNK);
    esp_ota_handle_t h = 0;
    psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
    uint8_t head[HEAD_LEN];
    size_t got_head = 0;
    int64_t total = 0;
    int next_pct = 25;
    const char *fail = NULL;
    esp_err_t e;

    if (!buf) {
        fail = "out of memory";
        goto done;
    }
    if (psa_hash_setup(&hash, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        fail = "SHA-256 unavailable";
        goto done;
    }
    if ((e = esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &h)) != ESP_OK) {
        snprintf(err, sizeof err, "could not prepare the app slot: %s", esp_err_to_name(e));
        fail = err;
        h = 0;
        goto done;
    }
    for (;;) {
        int n = esp_http_client_read(c, (char *)buf, CHUNK);
        if (n < 0) {
            fail = "the download broke off";
            goto done;
        }
        if (n == 0) {
            if (esp_http_client_is_complete_data_received(c) || len < 0)
                break;
            fail = "the download broke off";
            goto done;
        }
        if (got_head < HEAD_LEN) {
            size_t k = HEAD_LEN - got_head < (size_t)n ? HEAD_LEN - got_head : (size_t)n;
            memcpy(head + got_head, buf, k);
            got_head += k;
            if (got_head == HEAD_LEN) {
                const esp_image_header_t *ih = (const esp_image_header_t *)head;
                const esp_app_desc_t *ad = (const esp_app_desc_t *)(head + sizeof(esp_image_header_t) +
                                                                    sizeof(esp_image_segment_header_t));
                if (ih->magic != ESP_IMAGE_HEADER_MAGIC || ad->magic_word != ESP_APP_DESC_MAGIC_WORD) {
                    fail = "not an ESP32 firmware image";
                    goto done;
                }
                if (ih->chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID) {
                    fail = "the image is for another chip";
                    goto done;
                }
                if (strncmp(ad->project_name, esp_app_get_description()->project_name,
                            sizeof ad->project_name) != 0) {
                    snprintf(err, sizeof err, "the image is another project (%.32s)",
                             ad->project_name);
                    fail = err;
                    goto done;
                }
            }
        }
        psa_hash_update(&hash, buf, (size_t)n);
        if ((e = esp_ota_write(h, buf, (size_t)n)) != ESP_OK) {
            snprintf(err, sizeof err, "writing the app slot failed: %s", esp_err_to_name(e));
            fail = err;
            goto done;
        }
        total += n;
        if (len > 0 && total * 100 / len >= next_pct && next_pct < 100) {
            if (r->id)
                remote_reply("update", r->id, 1, "downloading", next_pct == 25 ? "25%" :
                             next_pct == 50 ? "50%" : "75%");
            next_pct += 25;
        }
    }
    if (len >= 0 && total != len) {
        fail = "the download is shorter than announced";
        goto done;
    }
    if (got_head < HEAD_LEN) {
        fail = "the image is too short";
        goto done;
    }
    uint8_t digest[32];
    size_t dl = 0;
    char hex[65];
    if (psa_hash_finish(&hash, digest, sizeof digest, &dl) != PSA_SUCCESS || dl != 32) {
        fail = "SHA-256 failed";
        goto done;
    }
    for (int i = 0; i < 32; i++)
        snprintf(hex + 2 * i, 3, "%02x", digest[i]);
    if (strcasecmp(hex, sha_hex) != 0) {
        fail = "the image's SHA-256 does not match the manifest";
        goto done;
    }
    e = esp_ota_end(h);
    h = 0;
    if (e != ESP_OK) {
        snprintf(err, sizeof err, "the image did not verify: %s", esp_err_to_name(e));
        fail = err;
        goto done;
    }
    if ((e = esp_ota_set_boot_partition(part)) != ESP_OK) {
        snprintf(err, sizeof err, "could not switch to the new image: %s", esp_err_to_name(e));
        fail = err;
        goto done;
    }

done:
    psa_hash_abort(&hash);
    if (h)
        esp_ota_abort(h);
    free(buf);
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    if (fail) {
        say(r, 0, "failed", "%s", fail);
        return;
    }
    say(r, 1, "installed", "installed %s (%lld bytes) in %s; restarting", version,
        (long long)total, part->label);
    remote_restart("new firmware");
}

static void check(struct run *r, bool force)
{
    char err[200], img[CFG_URL + 128];
    int64_t len = -1;
    const char *running = esp_app_get_description()->version;

    if (!r->url[0]) {
        say(r, 0, "failed", "no update manifest URL is set");
        return;
    }
    if (!net_has_ip()) {
        say(r, 0, "failed", "no network");
        return;
    }
    say(r, 1, "checking", "reading %s", r->url);
    esp_http_client_handle_t c = open_url(r, r->url, true, &len, err, sizeof err);
    if (!c) {
        say(r, 0, "failed", "%s", err);
        return;
    }
    char *body = malloc(MANIFEST_MAX);
    int got = 0, n;
    while (body && got < MANIFEST_MAX - 1 &&
           (n = esp_http_client_read(c, body + got, MANIFEST_MAX - 1 - got)) > 0)
        got += n;
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    if (!body) {
        say(r, 0, "failed", "out of memory");
        return;
    }
    cJSON *j = cJSON_ParseWithLength(body, (size_t)got);
    free(body);
    const cJSON *jv = cJSON_GetObjectItemCaseSensitive(j, "version");
    const cJSON *ju = cJSON_GetObjectItemCaseSensitive(j, "url");
    const cJSON *js = cJSON_GetObjectItemCaseSensitive(j, "sha256");
    const cJSON *jp = cJSON_GetObjectItemCaseSensitive(j, "project");
    const cJSON *jc = cJSON_GetObjectItemCaseSensitive(j, "chip");
    if (!cJSON_IsString(jv) || !cJSON_IsString(ju) || !cJSON_IsString(js)) {
        say(r, 0, "failed", "the manifest needs \"version\", \"url\" and \"sha256\" (strings)");
    } else if (!is_hex64(js->valuestring)) {
        say(r, 0, "failed", "the manifest's sha256 must be 64 hex digits");
    } else if (cJSON_IsString(jp) &&
               strcmp(jp->valuestring, esp_app_get_description()->project_name) != 0) {
        say(r, 0, "failed", "the manifest is for project %.40s", jp->valuestring);
    } else if (cJSON_IsString(jc) && strcasecmp(jc->valuestring, CONFIG_IDF_TARGET) != 0) {
        say(r, 0, "failed", "the manifest is for chip %.20s, not " CONFIG_IDF_TARGET,
            jc->valuestring);
    } else if (!force && strcmp(jv->valuestring, running) == 0) {
        say(r, 1, "up to date", "version %s is running", running);
    } else if (!resolve(r->url, ju->valuestring, img, sizeof img) ||
               strncasecmp(img, "https://", 8) != 0) {
        say(r, 0, "failed", "the image URL must be https");
    } else {
        install(r, jv->valuestring, img, js->valuestring);
    }
    cJSON_Delete(j);
}

static void schedule(bool soon)
{
    config_lock();
    bool on = g_cfg.ota_url[0] && g_cfg.ota_check_h;
    int64_t every = (int64_t)g_cfg.ota_check_h * HOUR_US;
    config_unlock();
    int64_t now = esp_timer_get_time();
    if (!on)
        s_next_us = 0;
    else if (soon)
        s_next_us = now + SOON_US;
    else
        s_next_us = now + every;
}

static void ota_task(void *arg)
{
    static struct run r;
    s_next_us = 0;
    config_lock();
    bool on = g_cfg.ota_url[0] && g_cfg.ota_check_h;
    config_unlock();
    if (on)
        s_next_us = esp_timer_get_time() + FIRST_CHECK_US;

    for (;;) {
        int64_t wait = s_next_us ? s_next_us - esp_timer_get_time() : HOUR_US;
        if (wait > HOUR_US)
            wait = HOUR_US;
        if (wait > 0)
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait / 1000) + 1);
        bool asked = s_requested;
        bool due = s_next_us && esp_timer_get_time() >= s_next_us;
        if (!asked && !due)
            continue;
        s_requested = false;
        s_busy = true;
        config_lock();
        memcpy(r.url, g_cfg.ota_url, sizeof r.url);
        memcpy(r.user, g_cfg.ota_user, sizeof r.user);
        memcpy(r.pass, g_cfg.ota_pass, sizeof r.pass);
        r.ca = g_cfg.ota_ca_pem ? strdup(g_cfg.ota_ca_pem) : NULL;
        config_unlock();
        r.id = asked ? s_req_id : NULL;
        if (asked || net_has_ip())
            check(&r, asked && s_force);
        free(r.ca);
        r.ca = NULL;
        s_busy = false;
        if (due || !s_next_us)
            schedule(!net_has_ip()); /* no network: try again soon */
    }
}

void ota_request(bool force, const char *id)
{
    if (s_busy || s_requested) {
        remote_reply("update", id, 0, "busy", "an update check is already running");
        return;
    }
    snprintf(s_req_id, sizeof s_req_id, "%s", id ? id : "");
    s_force = force;
    s_requested = true;
    if (s_task)
        xTaskNotifyGive(s_task);
}

void ota_settings_changed(void)
{
    schedule(true);
    if (s_task)
        xTaskNotifyGive(s_task);
}

const char *ota_state_text(void) { return s_state; }

void ota_init(void)
{
    ESP_LOGW(TAG, "firmware %s", esp_app_get_description()->version);
    xTaskCreate(ota_task, "ota", 8192, NULL, 2, &s_task);
}
