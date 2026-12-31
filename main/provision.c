/* Settings from the provisioning partition, moved into NVS on the first boot. */
#include "provision.h"

#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "config.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "remote.h"
#include "ring.h"

static const char *TAG = "provision";

#define PART_SUBTYPE 0x41
#define MAGIC "KPV1"
#define HDR 12

static uint32_t get32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void erase(const esp_partition_t *p, const char *why)
{
    esp_err_t err = esp_partition_erase_range(p, 0, p->size);
    if (err == ESP_OK)
        ESP_LOGW(TAG, "provisioning data erased (%s)", why);
    else
        ESP_LOGE(TAG, "provisioning data could not be erased: %s", esp_err_to_name(err));
}

/* Applies the JSON to a copy of the defaults and saves it. NULL, or what is wrong. */
static const char *import_json(const char *json, size_t len)
{
    static struct config c; /* large: not on the stack */
    cJSON *j = cJSON_ParseWithLength(json, len);
    if (!cJSON_IsObject(j)) {
        cJSON_Delete(j);
        return "not a JSON object";
    }
    memset(&c, 0, sizeof c);
    config_defaults(&c);
    /* A provisioned board's client ID is its gateway ID, so that the broker
       can limit the provisioning login to <prefix>/gateway/<client id>/#. */
    snprintf(c.client_id, sizeof c.client_id, "%s", gateway_id());
    c.remote_config = true;
    const char *err = remote_apply_json(j, &c);
    cJSON_Delete(j);
    if (!err)
        err = config_validate(&c);
    if (!err) {
        c.configured = true;
        if (config_save(&c) != ESP_OK)
            err = "the settings could not be saved";
    }
    config_free(&c);
    memset(&c, 0, sizeof c);
    return err;
}

void provision_import(void)
{
    const esp_partition_t *p =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, PART_SUBTYPE, "provision");
    uint8_t h[HDR];
    if (!p || p->size <= HDR || esp_partition_read(p, 0, h, HDR) != ESP_OK)
        return;
    if (get32(h) == 0xFFFFFFFFu)
        return; /* erased: nothing to import */
    if (memcmp(h, MAGIC, 4) != 0) {
        erase(p, "not provisioning data");
        return;
    }
    if (g_cfg.configured) {
        erase(p, "this board has settings already; they are kept");
        return;
    }
    uint32_t len = get32(h + 4), crc = get32(h + 8);
    if (len == 0 || len > p->size - HDR) {
        erase(p, "bad length");
        return;
    }
    char *json = heap_caps_malloc(len, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!json) {
        ESP_LOGE(TAG, "no memory for the provisioning data; trying again at the next boot");
        return;
    }
    const char *err = NULL;
    if (esp_partition_read(p, HDR, json, len) != ESP_OK)
        err = "unreadable";
    else if (ring_crc32(json, len) != crc)
        err = "checksum mismatch";
    else
        err = import_json(json, len);
    memset(json, 0, len);
    free(json);
    if (err && strcmp(err, "the settings could not be saved") == 0) {
        ESP_LOGE(TAG, "%s; trying again at the next boot", err);
        return; /* keep the data: nothing was imported */
    }
    if (err) {
        ESP_LOGE(TAG, "provisioning data refused: %s", err);
        erase(p, "refused");
        return;
    }
    config_load(); /* the imported settings, as saved */
    printf("Provisioned: Wi-Fi \"%s\"; MQTT %s://%s:%u as %s, topic %s/gateway/%s\n",
           g_cfg.wifi_ssid, scheme_name(g_cfg.scheme), g_cfg.host, g_cfg.port, g_cfg.user,
           g_cfg.topic, gateway_id());
    erase(p, "imported");
}
