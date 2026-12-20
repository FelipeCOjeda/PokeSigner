#include "touch.h"
#if CONFIG_PS_TOUCH_UI
#include "board.h"
#if CONFIG_PS_BOARD_CYD_28
#include "driver/gpio.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include <stdlib.h>

// The LCD uses SPI2 and the SD card uses SPI3. The XPT2046 is connected to
// separate GPIOs, so use its own small software SPI bus.
typedef struct {
    int16_t x0, x1, y0, y1;
    uint8_t swap;
} calibration_t;
static calibration_t calibration;
static bool calibrated;
#define CAL_LEFT 25
#define CAL_RIGHT (LCD_W - 25)
#define CAL_TOP 25
#define CAL_BOTTOM (LCD_H - TOUCH_FOOTER_HEIGHT - 25)

static uint16_t adc_read(uint8_t command) {
    gpio_set_level(PS_CYD_TOUCH_CS, 0);
    for (int bit = 7; bit >= 0; bit--) {
        gpio_set_level(PS_CYD_TOUCH_MOSI, (command >> bit) & 1);
        esp_rom_delay_us(1);
        gpio_set_level(PS_CYD_TOUCH_CLK, 1);
        esp_rom_delay_us(1);
        gpio_set_level(PS_CYD_TOUCH_CLK, 0);
    }
    uint16_t value = 0;
    for (int bit = 0; bit < 16; bit++) {
        gpio_set_level(PS_CYD_TOUCH_CLK, 1);
        esp_rom_delay_us(1);
        value = (value << 1) | gpio_get_level(PS_CYD_TOUCH_MISO);
        gpio_set_level(PS_CYD_TOUCH_CLK, 0);
        esp_rom_delay_us(1);
    }
    gpio_set_level(PS_CYD_TOUCH_CS, 1);
    return (value >> 3) & 0xfff;
}

static int median3(int a, int b, int c) {
    if (a > b) { int t = a; a = b; b = t; }
    if (b > c) b = c;
    return a > b ? a : b;
}

static int raw_touch(int *x, int *y) {
    if (gpio_get_level(PS_CYD_TOUCH_IRQ)) return 0;
    // Discard the first conversions after changing electrodes.
    adc_read(0xd0);
    int x1 = adc_read(0xd0), x2 = adc_read(0xd0), x3 = adc_read(0xd0);
    adc_read(0x90);
    int y1 = adc_read(0x90), y2 = adc_read(0x90), y3 = adc_read(0x90);
    if (gpio_get_level(PS_CYD_TOUCH_IRQ)) return 0;
    if (abs(x1 - x2) > 200 || abs(x2 - x3) > 200 ||
        abs(y1 - y2) > 200 || abs(y2 - y3) > 200) return -1;
    *x = median3(x1, x2, x3);
    *y = median3(y1, y2, y3);
    return 1;
}

static bool valid_calibration(const calibration_t *c) {
    return c->swap <= 1 && c->x0 >= 0 && c->x0 <= 4095 && c->x1 >= 0 && c->x1 <= 4095 &&
           c->y0 >= 0 && c->y0 <= 4095 && c->y1 >= 0 && c->y1 <= 4095 &&
           abs(c->x1 - c->x0) > 1000 && abs(c->y1 - c->y0) > 1000;
}

static int scale_axis(int value, int low, int high, int first, int last) {
    return first + (value - low) * (last - first) / (high - low);
}

int touch_init(void) {
    const gpio_config_t outputs = {
        .pin_bit_mask = (1ULL << PS_CYD_TOUCH_CS) | (1ULL << PS_CYD_TOUCH_CLK) |
                        (1ULL << PS_CYD_TOUCH_MOSI),
        .mode = GPIO_MODE_OUTPUT,
    };
    const gpio_config_t inputs = {
        .pin_bit_mask = (1ULL << PS_CYD_TOUCH_IRQ) | (1ULL << PS_CYD_TOUCH_MISO),
        .mode = GPIO_MODE_INPUT,
    };
    if (gpio_config(&outputs) != ESP_OK || gpio_config(&inputs) != ESP_OK) return -1;
    gpio_set_level(PS_CYD_TOUCH_CS, 1);
    gpio_set_level(PS_CYD_TOUCH_CLK, 0);
    nvs_handle_t h;
    if (nvs_open("ps_cyd_cal", NVS_READONLY, &h) == ESP_OK) {
        size_t n = sizeof(calibration);
        calibrated = nvs_get_blob(h, "touch_v1", &calibration, &n) == ESP_OK &&
                     n == sizeof(calibration) && valid_calibration(&calibration);
        nvs_close(h);
    }
    return 0;
}

bool touch_needs_calibration(void) { return !calibrated; }

static void sample_target(int *x, int *y) {
    int a, b;
    while (raw_touch(&a, &b) != 0) vTaskDelay(pdMS_TO_TICKS(20));
    for (;;) {
        if (raw_touch(&a, &b) == 1) {
            vTaskDelay(pdMS_TO_TICKS(60));
            if (raw_touch(x, y) == 1 && abs(*x - a) < 150 && abs(*y - b) < 150) break;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    while (raw_touch(&a, &b) != 0) vTaskDelay(pdMS_TO_TICKS(20));
}

int touch_calibrate(void (*draw_target)(int, int)) {
    const int px[4] = {CAL_LEFT, CAL_RIGHT, CAL_LEFT, CAL_RIGHT};
    const int py[4] = {CAL_TOP, CAL_TOP, CAL_BOTTOM, CAL_BOTTOM};
    for (;;) {
        int x[4], y[4];
        for (int i = 0; i < 4; i++) {
            draw_target(px[i], py[i]);
            sample_target(&x[i], &y[i]);
        }
        calibration_t c = {.swap = abs(y[1] - y[0]) > abs(x[1] - x[0])};
        if (c.swap) for (int i = 0; i < 4; i++) {
            int t = x[i]; x[i] = y[i]; y[i] = t;
        }
        c.x0 = (x[0] + x[2]) / 2;
        c.x1 = (x[1] + x[3]) / 2;
        c.y0 = (y[0] + y[1]) / 2;
        c.y1 = (y[2] + y[3]) / 2;
        if (!valid_calibration(&c) || abs(x[0] - x[2]) > 400 || abs(x[1] - x[3]) > 400 ||
            abs(y[0] - y[1]) > 400 || abs(y[2] - y[3]) > 400) continue;
        calibration = c;
        calibrated = true;
        nvs_handle_t h;
        if (nvs_open("ps_cyd_cal", NVS_READWRITE, &h) == ESP_OK) {
            esp_err_t err = nvs_set_blob(h, "touch_v1", &calibration, sizeof(calibration));
            if (err == ESP_OK) nvs_commit(h);
            nvs_close(h);
        }
        return 0;
    }
}

int touch_read(int *x, int *y) {
    int rx, ry;
    if (!calibrated) return -1;
    const int result = raw_touch(&rx, &ry);
    if (result != 1) return result;
    if (calibration.swap) { int t = rx; rx = ry; ry = t; }
    *x = scale_axis(rx, calibration.x0, calibration.x1, CAL_LEFT, CAL_RIGHT);
    *y = scale_axis(ry, calibration.y0, calibration.y1, CAL_TOP, CAL_BOTTOM);
    if (*x < 0) *x = 0;
    if (*x >= LCD_W) *x = LCD_W - 1;
    if (*y < 0) *y = 0;
    if (*y >= LCD_H) *y = LCD_H - 1;
    return 1;
}
#else
#include "driver/i2c_master.h"
#include <stdio.h>

static i2c_master_dev_handle_t device;

int touch_init(void) {
    i2c_master_bus_handle_t bus;
    const i2c_master_bus_config_t config = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PS_S3_TOUCH_SDA,
        .scl_io_num = PS_S3_TOUCH_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&config, &bus);
    if (err != ESP_OK) {
        printf("Touch I2C SDA=%d SCL=%d: %s\n", PS_S3_TOUCH_SDA, PS_S3_TOUCH_SCL, esp_err_to_name(err));
        return -1;
    }
    const i2c_device_config_t panel = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = PS_S3_TOUCH_ADDRESS,
        .scl_speed_hz = 100000,
    };
    err = i2c_master_probe(bus, panel.device_address, 100);
    if (err == ESP_OK) err = i2c_master_bus_add_device(bus, &panel, &device);
    if (err != ESP_OK) {
        printf("Touch I2C 0x%02x SDA=%d SCL=%d: %s\n", PS_S3_TOUCH_ADDRESS,
               PS_S3_TOUCH_SDA, PS_S3_TOUCH_SCL, esp_err_to_name(err));
        i2c_del_master_bus(bus);
        return -1;
    }
    return 0;
}

int touch_read(int *x, int *y) {
#if CONFIG_PS_S3_JC3248W535C
    // The Guition BSP requests a single 8-byte report and uses the point
    // count for contact/release. Do not interpret reserved event bits.
    uint8_t data[8];
    const uint8_t request[] = {0xb5, 0xab, 0xa5, 0x5a, 0, 0, 0, sizeof(data), 0, 0, 0};
    if (!device || i2c_master_transmit(device, request, sizeof(request), 30) != ESP_OK ||
        i2c_master_receive(device, data, sizeof(data), 30) != ESP_OK) return -1;
    // The controller can return a gesture report after lifting the finger.
    // It may retain coordinates from the previous contact in that report.
    const int count = data[1];
    if (data[0] != 0 || count == 0) return 0;
    if (count != 1) return -1;
    const int raw_x = ((data[2] & 0x0f) << 8) | data[3];
    const int raw_y = ((data[4] & 0x0f) << 8) | data[5];
#else
    const uint8_t reg = 0x02;
    uint8_t data[5];
    if (!device || i2c_master_transmit_receive(device, &reg, 1, data, sizeof(data), 30) != ESP_OK)
        return -1;
    const int count = data[0] & 0x0f;
    if (count == 0) return 0;
    if (count != 1) return -1;
    const int raw_x = ((data[1] & 0x0f) << 8) | data[2];
    const int raw_y = ((data[3] & 0x0f) << 8) | data[4];
#endif
    *x = PS_S3_TOUCH_SWAP ? raw_y : raw_x;
    *y = PS_S3_TOUCH_SWAP ? raw_x : raw_y;
    if (*x >= LCD_W || *y >= LCD_H) return -1;
    if (PS_S3_TOUCH_FLIP_X) *x = LCD_W - 1 - *x;
    if (PS_S3_TOUCH_FLIP_Y) *y = LCD_H - 1 - *y;
    return 1;
}
#endif
#endif
