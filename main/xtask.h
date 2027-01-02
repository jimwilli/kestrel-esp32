/*
 * Tasks whose stacks go in PSRAM, leaving internal RAM for TLS (which must
 * stay there: PSRAM is not encrypted). Only for tasks that never write to
 * flash (the cache is off then, and a PSRAM stack cannot be used) and hold
 * no secrets. Falls back to internal RAM on boards without PSRAM.
 */
#ifndef XTASK_H
#define XTASK_H

#include <stdbool.h>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

/* Returns true if created; *ext (may be NULL) says whether in PSRAM. */
static inline bool xtask_create(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                                UBaseType_t prio, bool *ext)
{
    TaskHandle_t h;
    bool in_psram = xTaskCreatePinnedToCoreWithCaps(fn, name, stack, arg, prio, &h, tskNO_AFFINITY,
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
    if (ext) *ext = in_psram;
    return in_psram || xTaskCreate(fn, name, stack, arg, prio, NULL) == pdPASS;
}

/* Ends the calling task, created by xtask_create with *ext as given. */
static inline void xtask_exit(bool ext)
{
    if (ext)
        vTaskDeleteWithCaps(NULL);
    else
        vTaskDelete(NULL);
}

#endif
