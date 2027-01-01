#include "i2cbus.h"

#include <stdio.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "i2c";

#if CONFIG_KESTREL_I2C

static i2c_master_bus_handle_t s_bus;
static bool s_tried;

i2c_master_bus_handle_t i2cbus_get(void)
{
    static StaticSemaphore_t buf;
    static SemaphoreHandle_t lock;
    if (!lock) lock = xSemaphoreCreateMutexStatic(&buf); /* first call is from app_main */
    xSemaphoreTake(lock, portMAX_DELAY);
    if (!s_tried) {
        s_tried = true;
        /* Idle, both lines should read high (pulled up). Low means a short,
           a device holding it, or devices without power. */
        int lv[2], pins[2] = {CONFIG_KESTREL_I2C_SDA_GPIO, CONFIG_KESTREL_I2C_SCL_GPIO};
        for (int i = 0; i < 2; i++) {
            gpio_reset_pin(pins[i]);
            gpio_set_direction(pins[i], GPIO_MODE_INPUT);
            gpio_set_pull_mode(pins[i], GPIO_FLOATING);
            vTaskDelay(1);
            lv[i] = gpio_get_level(pins[i]);
            gpio_set_pull_mode(pins[i], GPIO_PULLUP_ONLY);
            vTaskDelay(1);
            lv[i] |= gpio_get_level(pins[i]) << 1; /* bit 0: no pull-up; bit 1: internal pull-up */
        }
        if (lv[0] != 3 || lv[1] != 3)
            printf("I2C lines idle: SDA %s, SCL %s (want high, high)\n",
                   lv[0] & 1 ? "high" : lv[0] ? "high only with internal pull-up" : "LOW",
                   lv[1] & 1 ? "high" : lv[1] ? "high only with internal pull-up" : "LOW");
        i2c_master_bus_config_t bc = {
            .i2c_port = -1,
            .sda_io_num = CONFIG_KESTREL_I2C_SDA_GPIO,
            .scl_io_num = CONFIG_KESTREL_I2C_SCL_GPIO,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .flags.enable_internal_pullup = true, /* the boards have their own too */
        };
        esp_err_t err = i2c_new_master_bus(&bc, &s_bus);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "bus on SDA %d, SCL %d failed: %s", CONFIG_KESTREL_I2C_SDA_GPIO,
                     CONFIG_KESTREL_I2C_SCL_GPIO, esp_err_to_name(err));
            s_bus = NULL;
        } else {
            char found[64] = "";
            size_t n = 0;
            for (int a = 0x08; a < 0x78 && n + 6 < sizeof found; a++)
                if (i2c_master_probe(s_bus, a, 20) == ESP_OK)
                    n += snprintf(found + n, sizeof found - n, " 0x%02X", a);
            printf("I2C (SDA %d, SCL %d):%s\n", CONFIG_KESTREL_I2C_SDA_GPIO, CONFIG_KESTREL_I2C_SCL_GPIO,
                   n ? found : " nothing found");
        }
    }
    xSemaphoreGive(lock);
    return s_bus;
}

i2c_master_dev_handle_t i2cbus_device(uint8_t addr)
{
    i2c_master_bus_handle_t bus = i2cbus_get();
    if (!bus || i2c_master_probe(bus, addr, 50) != ESP_OK) return NULL;
    i2c_device_config_t dc = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = CONFIG_KESTREL_I2C_HZ,
    };
    i2c_master_dev_handle_t dev;
    if (i2c_master_bus_add_device(bus, &dc, &dev) != ESP_OK) return NULL;
    return dev;
}

#else

i2c_master_bus_handle_t i2cbus_get(void) { return NULL; }
i2c_master_dev_handle_t i2cbus_device(uint8_t addr) { (void)addr; (void)TAG; return NULL; }

#endif
