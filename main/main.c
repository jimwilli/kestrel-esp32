/*
 * Kestrel DROP gateway: listens for Kestrel DROPs, connects to each one,
 * and sends their readings to an MQTT broker (and the console).
 */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "box.h"
#include "cache.h"
#include "config.h"
#include "display.h"
#include "esp_log.h"
#include "gps.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "net.h"
#include "nvs_flash.h"
#include "ota.h"
#include "provision.h"
#include "remote.h"
#include "report.h"
#include "setup.h"
#include "watch.h"

static void host_task(void *param)
{
    nimble_port_run(); /* returns only if nimble_port_stop() is called */
    nimble_port_freertos_deinit();
}

void app_main(void)
{
    /* Settings, and Wi-Fi/Bluetooth calibration. With NVS encryption, the
       first boot burns the key (an HMAC key in eFuse, never readable) and
       NVS written before without encryption cannot be read: it is erased,
       and the board starts from its provisioning data or the setup page. */
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        ESP_LOGW("main", "NVS unusable (%s); erasing it", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    setenv("TZ", "UTC0", 1);
    tzset();
    config_load();
    provision_import();

    printf("\nKestrel DROP gateway %s\n", gateway_id());
    box_init(); /* prints the key fingerprint */
#ifdef CONFIG_KESTREL_BOX_SELFTEST
    box_selftest();
#endif
    display_init(); /* shows the fingerprint, for boards without a console */
    if (g_cfg.configured)
        printf("Wi-Fi \"%s\"; MQTT %s%s%s:%u; hold BOOT for 3 s for setup.\n", g_cfg.wifi_ssid,
               g_cfg.host[0] ? scheme_name(g_cfg.scheme) : "(none)",
               g_cfg.host[0] ? "://" : "", g_cfg.host, g_cfg.port);
    if (g_cfg.sample_s)
        printf("Keeping one DROP reading per %u s; reporting every %u s.\n", g_cfg.sample_s,
               g_cfg.report_s);
    else
        printf("Keeping every DROP reading; reporting every %u s.\n", g_cfg.report_s);

    cache_init();
    report_init();
    remote_init();
    net_init();
    ota_init();
    setup_init();
    gps_init();

    err = nimble_port_init();
    if (err != ESP_OK) {
        printf("Bluetooth failed to start: %s\n", esp_err_to_name(err));
        return;
    }
    watch_init();
    nimble_port_freertos_init(host_task);
}
