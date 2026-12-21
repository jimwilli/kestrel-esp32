/*
 * Kestrel DROP watcher: listens for every Kestrel DROP in range, connects to
 * each one, and prints its readings to the console.
 */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "esp_log.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nvs_flash.h"
#include "report.h"
#include "watch.h"

static void host_task(void *param)
{
    nimble_port_run(); /* returns only if nimble_port_stop() is called */
    nimble_port_freertos_deinit();
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init(); /* the Bluetooth controller keeps calibration here */
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    setenv("TZ", "UTC0", 1);
    tzset();

    printf("\nKestrel DROP watcher\n");
    err = nimble_port_init();
    if (err != ESP_OK) {
        printf("Bluetooth failed to start: %s\n", esp_err_to_name(err));
        return;
    }
    report_init();
    watch_init();
    nimble_port_freertos_init(host_task);
}
