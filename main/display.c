#include "display.h"

#include <stdio.h>
#include <string.h>

#include "box.h"
#include "config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "net.h"
#include "oled.h"
#include "provision.h"
#include "sdkconfig.h"
#include "setup.h"
#include "xtask.h"

#if CONFIG_KESTREL_DISPLAY

/* One line (21 characters at most) saying what the gateway is doing. */
static void status_line(char *out, size_t n)
{
    if (!g_cfg.configured)
        snprintf(out, n, "Not set up");
    else if (!net_has_ip())
        snprintf(out, n, "Joining Wi-Fi...");
    else if (!net_online())
        snprintf(out, n, "Connecting to broker");
    else if (strcmp(g_cfg.topic, PROVISION_TOPIC) == 0)
        snprintf(out, n, "Awaiting approval");
    else
        snprintf(out, n, "Online: %.13s", g_cfg.topic);
}

/* While setup is open: how to reach the page, and the code. */
static void draw_setup(void)
{
    char line[32], ip[16];
    int left = setup_seconds_left() % 3600;
    oled_clear();
    snprintf(line, sizeof line, "SETUP  %d:%02d left", left / 60, left % 60);
    oled_text_center(0, line, 1);
    oled_text_center(1, setup_ssid(), 1);
    oled_text_center(2, "Password and code", 1);
    oled_text_center(3, setup_code(), 2);
    oled_text_center(5, "http://192.168.4.1", 1);
    if (net_sta_ip(ip, sizeof ip)) {
        snprintf(line, sizeof line, "http://%.15s", ip);
        oled_text_center(6, line, 1);
    }
    oled_show();
}

static void draw(void)
{
    char line[24];
    if (setup_active()) {
        draw_setup();
        return;
    }
    oled_clear();
    snprintf(line, sizeof line, "Gateway %s", gateway_id());
    oled_text_center(0, line, 1);

    const char *fp = box_fingerprint(); /* XXXX-XXXX-XXXX-XXXX */
    if (strlen(fp) == 19) {
        oled_text_center(1, "Key fingerprint", 1);
        char half[10];
        memcpy(half, fp, 9), half[9] = 0;
        oled_text_center(2, half, 2);
        memcpy(half, fp + 10, 9), half[9] = 0;
        oled_text_center(4, half, 2);
    } else {
        oled_text_center(3, "No key", 1);
    }

    oled_hline(55);
    status_line(line, sizeof line);
    oled_text_center(7, line, 1);
    oled_show();
}

static void display_task(void *arg)
{
    for (;;) {
        draw(); /* sends only the rows that changed */
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void display_init(void)
{
    if (!oled_init()) return;
    draw();
    xtask_create(display_task, "display", 3072, NULL, tskIDLE_PRIORITY + 1, NULL);
}

#else

void display_init(void) {}

#endif
