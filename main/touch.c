#include "touch.h"
#if CONFIG_PS_BOARD_S3_TOUCH
#include "board.h"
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
