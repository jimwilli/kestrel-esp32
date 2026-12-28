#include "cache.h"

#include <string.h>

#include "esp_log.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

static const char *TAG = "cache";

#define PART_SUBTYPE 0x40
#define SAVE_EVERY 25            /* messages sent */
#define SAVE_US (60 * 1000000LL) /* or this long */

static const esp_partition_t *s_part;
static struct ring s_ring;
static SemaphoreHandle_t s_lock;
static unsigned s_unsaved;
static int64_t s_saved_at;

static int p_read(void *ctx, uint32_t off, void *buf, size_t n)
{
    return esp_partition_read(s_part, off, buf, n) != ESP_OK;
}
static int p_write(void *ctx, uint32_t off, const void *buf, size_t n)
{
    return esp_partition_write(s_part, off, buf, n) != ESP_OK;
}
static int p_erase(void *ctx, uint32_t off, size_t n)
{
    return esp_partition_erase_range(s_part, off, n) != ESP_OK;
}

static bool load_pos(struct ring_pos *p)
{
    nvs_handle_t h;
    size_t n = sizeof *p;
    bool ok = false;
    if (nvs_open("kestrel", NVS_READONLY, &h) == ESP_OK) {
        ok = nvs_get_blob(h, "cache_rd", p, &n) == ESP_OK && n == sizeof *p;
        nvs_close(h);
    }
    return ok;
}

static void save_locked(void)
{
    nvs_handle_t h;
    if (nvs_open("kestrel", NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_blob(h, "cache_rd", &s_ring.rd, sizeof s_ring.rd) == ESP_OK)
            nvs_commit(h);
        nvs_close(h);
    }
    s_unsaved = 0;
    s_saved_at = esp_timer_get_time();
}

bool cache_init(void)
{
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, PART_SUBTYPE, "cache");
    if (!s_part)
        return false;
    struct ring_flash f = {p_read, p_write, p_erase, NULL,
                           s_part->size / RING_SECTOR * RING_SECTOR};
    struct ring_pos rd;
    bool have = load_pos(&rd);
    if (ring_open(&s_ring, &f, have ? &rd : NULL) != 0) {
        ESP_LOGE(TAG, "flash cache could not be read");
        s_part = NULL;
        return false;
    }
    s_lock = xSemaphoreCreateMutex();
    s_saved_at = esp_timer_get_time();
    uint32_t pend = ring_pending_bytes(&s_ring);
    ESP_LOGW(TAG, "flash cache %lu KB; %lu KB waiting to be sent", (unsigned long)(f.size / 1024),
             (unsigned long)(pend / 1024));
    return true;
}

bool cache_available(void) { return s_part != NULL; }

bool cache_put(const char *topic, const uint8_t *data, size_t len)
{
    if (!s_part)
        return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t before = s_ring.dropped;
    int r = ring_append(&s_ring, topic, data, len);
    uint32_t lost = s_ring.dropped - before;
    xSemaphoreGive(s_lock);
    if (lost)
        ESP_LOGW(TAG, "flash cache full: %lu unsent messages erased", (unsigned long)lost);
    if (r == -1)
        ESP_LOGW(TAG, "flash cache write failed");
    return r == 0;
}

bool cache_peek(char *topic, uint8_t *data, size_t *len)
{
    if (!s_part)
        return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int r = ring_peek(&s_ring, topic, data, len);
    xSemaphoreGive(s_lock);
    return r == 1;
}

void cache_consume(void)
{
    if (!s_part)
        return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ring_consume(&s_ring);
    if (++s_unsaved >= SAVE_EVERY || esp_timer_get_time() - s_saved_at > SAVE_US ||
        ring_pending_bytes(&s_ring) == 0)
        save_locked();
    xSemaphoreGive(s_lock);
}

void cache_save(void)
{
    if (!s_part)
        return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_unsaved)
        save_locked();
    xSemaphoreGive(s_lock);
}

void cache_get_stats(struct cache_stats *s)
{
    memset(s, 0, sizeof *s);
    if (!s_part)
        return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s->size = s_ring.f.size;
    s->pending = ring_pending_bytes(&s_ring);
    s->dropped = s_ring.dropped;
    xSemaphoreGive(s_lock);
}
